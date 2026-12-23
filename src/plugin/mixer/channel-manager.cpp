#include "plugin/mixer/channel-manager.hpp"
#include "core/blend.hpp"
#include "plugin/mixer/compositor-filter.hpp"
#include "plugin/module-paths.hpp"
#include "plugin/tempo/tempo-service.hpp"

#include <obs-frontend-api.h>

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStringList>
#include <QTimer>

#include <util/platform.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace pm {

static_assert((int)BoundsType::None == OBS_BOUNDS_NONE && (int)BoundsType::Stretch == OBS_BOUNDS_STRETCH &&
		      (int)BoundsType::ScaleInner == OBS_BOUNDS_SCALE_INNER &&
		      (int)BoundsType::ScaleOuter == OBS_BOUNDS_SCALE_OUTER &&
		      (int)BoundsType::MaxOnly == OBS_BOUNDS_MAX_ONLY,
	      "core BoundsType must mirror obs_bounds_type");
static_assert(kAlignTopLeft == (OBS_ALIGN_LEFT | OBS_ALIGN_TOP), "core alignment must mirror libobs");

namespace {

constexpr const char *kClipSourceId = "pm_clip_source";

// Filter names. obs-midi-mg binds to them by name, so they are fixed.
constexpr const char *kColorFilter = "Color Correction";
constexpr const char *kGridFilter = "Grid";
constexpr const char *kDistortFilter = "Distort";
constexpr const char *kKeyFilter = "Chroma Key";
constexpr const char *kOpacityFilter = "Opacity";
constexpr const char *kMasterFilter = "Master";
constexpr const char *kCompositorFilter = "Blend";

constexpr const char *kColorFilterId = "color_filter_v2";
constexpr const char *kShaderFilterId = "shader_filter";
constexpr const char *kKeyFilterId = "chroma_key_filter_v2";

// The colour a key type stands for, as chroma-key-filter.c resolves it.
uint32_t keyPresetColor(const char *type, uint32_t custom)
{
	if (strcmp(type, "green") == 0) {
		return 0x00FF00;
	}
	if (strcmp(type, "blue") == 0) {
		return 0xFF9900;
	}
	if (strcmp(type, "magenta") == 0) {
		return 0xFF00FF;
	}
	return custom & 0xFFFFFF;
}

struct BlendName {
	obs_blending_type type;
	const char *name;
};

constexpr BlendName kBlendNames[] = {
	{OBS_BLEND_NORMAL, "normal"},     {OBS_BLEND_ADDITIVE, "additive"}, {OBS_BLEND_SUBTRACT, "subtract"},
	{OBS_BLEND_SCREEN, "screen"},     {OBS_BLEND_MULTIPLY, "multiply"}, {OBS_BLEND_LIGHTEN, "lighten"},
	{OBS_BLEND_DARKEN, "darken"},
};

const char *blendName(obs_blending_type type)
{
	for (const BlendName &b : kBlendNames) {
		if (b.type == type) {
			return b.name;
		}
	}
	return "normal";
}

obs_blending_type blendType(const std::string &name)
{
	for (const BlendName &b : kBlendNames) {
		if (name == b.name) {
			return b.type;
		}
	}
	return OBS_BLEND_NORMAL;
}

bool isScene(obs_source_t *source)
{
	return source && obs_scene_from_source(source) != nullptr;
}

std::string uuidOf(obs_source_t *source)
{
	const char *uuid = source ? obs_source_get_uuid(source) : nullptr;
	return uuid ? uuid : "";
}

PixelTransform itemTransform(obs_sceneitem_t *item)
{
	obs_transform_info info;
	obs_sceneitem_get_info2(item, &info);
	obs_sceneitem_crop crop;
	obs_sceneitem_get_crop(item, &crop);
	PixelTransform t;
	t.posX = info.pos.x;
	t.posY = info.pos.y;
	t.rot = info.rot;
	t.scaleX = info.scale.x;
	t.scaleY = info.scale.y;
	t.alignment = info.alignment;
	t.boundsType = (BoundsType)info.bounds_type;
	t.boundsAlignment = info.bounds_alignment;
	t.boundsX = info.bounds.x;
	t.boundsY = info.bounds.y;
	t.cropToBounds = info.crop_to_bounds;
	t.cropLeft = crop.left;
	t.cropTop = crop.top;
	t.cropRight = crop.right;
	t.cropBottom = crop.bottom;
	return t;
}

void setItemTransform(obs_sceneitem_t *item, const PixelTransform &t)
{
	obs_transform_info info = {};
	vec2_set(&info.pos, (float)t.posX, (float)t.posY);
	info.rot = (float)t.rot;
	vec2_set(&info.scale, (float)t.scaleX, (float)t.scaleY);
	info.alignment = t.alignment;
	info.bounds_type = (obs_bounds_type)t.boundsType;
	info.bounds_alignment = t.boundsAlignment;
	vec2_set(&info.bounds, (float)t.boundsX, (float)t.boundsY);
	info.crop_to_bounds = t.cropToBounds;
	obs_sceneitem_crop crop = {t.cropLeft, t.cropTop, t.cropRight, t.cropBottom};
	obs_sceneitem_defer_update_begin(item);
	obs_sceneitem_set_info2(item, &info);
	obs_sceneitem_set_crop(item, &crop);
	obs_sceneitem_defer_update_end(item);
}

bool sameFit(const PixelTransform &a, const PixelTransform &b)
{
	auto near = [](double x, double y) { return std::abs(x - y) < 0.5; };
	return a.boundsType == b.boundsType && near(a.boundsX, b.boundsX) && near(a.boundsY, b.boundsY) &&
	       near(a.posX, b.posX) && near(a.posY, b.posY) && near(a.rot, b.rot) && a.alignment == b.alignment &&
	       a.cropToBounds == b.cropToBounds;
}

// Items of a scene, bottom first, without references.
std::vector<obs_sceneitem_t *> sceneItems(obs_scene_t *scene)
{
	std::vector<obs_sceneitem_t *> items;
	if (!scene) {
		return items;
	}
	obs_scene_enum_items(
		scene,
		[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
			static_cast<std::vector<obs_sceneitem_t *> *>(param)->push_back(item);
			return true;
		},
		&items);
	return items;
}

// Private setting on CH n and CH n FX: the channel number, marking the
// scene as the mixer's own. Saved with the collection.
constexpr const char *kChannelMark = "projection-mapping.vj-channel";

long long channelMark(obs_source_t *source)
{
	OBSDataAutoRelease data = obs_source_get_private_settings(source);
	return obs_data_get_int(data, kChannelMark);
}

void markChannel(obs_source_t *source, int channel)
{
	OBSDataAutoRelease data = obs_source_get_private_settings(source);
	obs_data_set_int(data, kChannelMark, channel);
}

// Whether CH n and CH n FX (either may be null) are the mixer's own.
bool ownChannelScenes(int ch, obs_source_t *chSource, obs_source_t *fx)
{
	// Missing ones are made, not taken over.
	if (!chSource && !fx) {
		return true;
	}
	// Marked; a missing partner (deleted by hand) is made again.
	auto marked = [ch](obs_source_t *source) { return !source || (isScene(source) && channelMark(source) == ch); };
	if (marked(chSource) && marked(fx)) {
		return true;
	}
	if (!isScene(chSource) || !isScene(fx)) {
		return false;
	}
	// Scenes from builds before the mark (a channel since hidden, never
	// marked): the whole structure, not a default filter name alone.
	auto hasFilter = [](obs_source_t *source, const char *name, const char *id) {
		OBSSourceAutoRelease filter = obs_source_get_filter_by_name(source, name);
		return filter && strcmp(obs_source_get_unversioned_id(filter), id) == 0;
	};
	const std::vector<obs_sceneitem_t *> items = sceneItems(obs_scene_from_source(chSource));
	return items.size() == 1 && obs_sceneitem_get_source(items[0]) == fx &&
	       hasFilter(chSource, kOpacityFilter, "color_filter") && hasFilter(fx, kColorFilter, "color_filter");
}

QString takeOverMessage(const QStringList &taken, const char *remedy)
{
	return QString("These already exist in this collection, and the mixer would take them over: %1.\n%2")
		.arg(taken.join(", "), remedy);
}

OBSSourceAutoRelease ensureScene(const std::string &name, bool *conflict = nullptr)
{
	OBSSourceAutoRelease existing = obs_get_source_by_name(name.c_str());
	if (existing) {
		if (isScene(existing)) {
			return existing;
		}
		blog(LOG_WARNING, "[vj-mixer] \"%s\" exists but is not a scene; rename it to use the mixer",
		     name.c_str());
		if (conflict) {
			*conflict = true;
		}
		return nullptr;
	}
	// The frontend adds new public scenes to the bottom of the scene list
	// and keeps them alive.
	obs_scene_t *scene = obs_scene_create(name.c_str());
	OBSSourceAutoRelease source = obs_source_get_ref(obs_scene_get_source(scene));
	obs_scene_release(scene);
	return source;
}

OBSSourceAutoRelease ensureFilter(obs_source_t *parent, const char *name, const char *id, obs_data_t *settings,
				  bool enabled)
{
	OBSSourceAutoRelease filter = obs_source_get_filter_by_name(parent, name);
	if (!filter) {
		filter = obs_source_create_private(id, name, settings);
		if (!filter) {
			return nullptr;
		}
		obs_source_set_enabled(filter, enabled);
		obs_source_filter_add(parent, filter);
	}
	return filter;
}

// Puts a filter at `position` in applied order (0 = applied first).
// libobs stores filters outermost first, so that is index count-1-position.
void placeFilter(obs_source_t *parent, obs_source_t *filter, size_t position, bool fromEnd = false)
{
	if (!filter) {
		return;
	}
	const size_t count = obs_source_filter_count(parent);
	if (position >= count) {
		return;
	}
	const size_t index = fromEnd ? position : count - 1 - position;
	if (obs_source_filter_get_index(parent, filter) != (int)index) {
		obs_source_filter_set_index(parent, filter, index);
	}
}

double settingDouble(obs_source_t *source, const char *key, double fallback)
{
	if (!source) {
		return fallback;
	}
	OBSDataAutoRelease settings = obs_source_get_settings(source);
	if (!obs_data_has_user_value(settings, key) && !obs_data_has_default_value(settings, key)) {
		return fallback;
	}
	return obs_data_get_double(settings, key);
}

// --- Distort ----------------------------------------------------------------
//
// Distort's amount (0-100) is kept in the filter's settings under
// kDistortAmount. A shader that declares its own `threshold` slider (an
// older custom copy of VHS.shader) gets the amount there. obs-shaderfilter's
// stock VHS.shader has none, so the amount scales its four strength sliders
// from none to full instead, which is what that custom copy's threshold
// did. Wave size and alpha are left alone.

constexpr const char *kDistortAmount = "pm_distort_amount";

struct VhsStrength {
	const char *key;
	double none; // the value at amount 0
	double full; // the stock shader's default, at amount 100
};
// noiseQuality is a line count the shader divides by (its slider starts at
// 1), so it starts at 1 and not 0: at 0 the whole channel went black.
constexpr VhsStrength kVhsStrengths[] = {
	{"offsetIntensity", 0.0, 0.02},
	{"noiseQuality", 1.0, 250.0},
	{"noiseIntensity", 0.0, 0.88},
	{"colorOffsetIntensity", 0.0, 1.3},
};

// Whether the shader file declares a `threshold` uniform. Read once per path.
bool shaderHasThreshold(const std::string &path)
{
	static std::map<std::string, bool> known;
	if (path.empty()) {
		return false;
	}
	if (auto it = known.find(path); it != known.end()) {
		return it->second;
	}
	QFile file(QString::fromStdString(path));
	const bool has = file.open(QIODevice::ReadOnly) &&
			 QString::fromUtf8(file.readAll()).contains(QRegularExpression("uniform\\s+float\\s+threshold\\b"));
	known[path] = has;
	return has;
}

void setDistortSettings(obs_data_t *settings, double amount, bool threshold)
{
	obs_data_set_double(settings, kDistortAmount, amount);
	if (threshold) {
		obs_data_set_double(settings, "threshold", amount);
		return;
	}
	for (const VhsStrength &s : kVhsStrengths) {
		obs_data_set_double(settings, s.key, s.none + (s.full - s.none) * amount / 100.0);
	}
}

// Filters made before kDistortAmount existed kept it in `threshold`.
double distortAmountOf(obs_source_t *distort)
{
	OBSDataAutoRelease settings = obs_source_get_settings(distort);
	if (obs_data_has_user_value(settings, kDistortAmount)) {
		return obs_data_get_double(settings, kDistortAmount);
	}
	return settingDouble(distort, "threshold", 0.0);
}

// A channel's Grid or Distort filter follows the shader the mixer uses now:
// the path in the settings or the built-in one. A filter made earlier can
// point elsewhere: the old one-machine default (MixerSettings::kLegacy*), a
// path since changed in the settings, or a built-in file that has moved (a
// portable OBS opened by an installed one). It keeps its other settings; a
// distort's amount is rewritten for the new shader, which also repairs a
// stock VHS filter saved with noiseQuality 0 (it divides by it: all black).
void followShaderPath(int ch, obs_source_t *f, const std::string &path, bool distort)
{
	if (!f || path.empty()) {
		return;
	}
	OBSDataAutoRelease settings = obs_source_get_settings(f);
	const bool moved = path != obs_data_get_string(settings, "shader_file_name");
	const bool threshold = shaderHasThreshold(path);
	const bool broken = distort && !threshold && obs_data_get_double(settings, "noiseQuality") < 1.0;
	if (!moved && !broken) {
		return;
	}
	OBSDataAutoRelease changes = obs_data_create();
	obs_data_set_string(changes, "shader_file_name", path.c_str());
	if (distort) {
		setDistortSettings(changes, std::clamp(distortAmountOf(f), 0.0, 100.0), threshold);
	}
	obs_source_update(f, changes);
	if (moved) {
		blog(LOG_INFO, "[projection-mapping] mixer: CH %d %s now uses %s", ch, obs_source_get_name(f),
		     path.c_str());
	}
}

} // namespace

ChannelManager::ChannelManager(QObject *parent)
	: QObject(parent),
	  saveTimer_(new QTimer(this)),
	  canvasTimer_(new QTimer(this)),
	  masterTimer_(new QTimer(this))
{
	// Assignments live in the scene collection; debounce so dragging a
	// slider does not trigger a save per step.
	saveTimer_->setSingleShot(true);
	saveTimer_->setInterval(1000);
	connect(saveTimer_, &QTimer::timeout, this, [] { obs_frontend_save(); });

	// libobs has no canvas-resize signal; profile switches and Settings >
	// Video both land here within a second.
	canvasTimer_->setInterval(1000);
	connect(canvasTimer_, &QTimer::timeout, this, &ChannelManager::checkCanvas);
	canvasTimer_->start();

	masterTimer_->setInterval(16);
	connect(masterTimer_, &QTimer::timeout, this, [this] {
		const qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - masterStartMs_;
		const double t = masterDurationMs_ > 0 ? std::min(1.0, (double)elapsed / masterDurationMs_) : 1.0;
		OBSSourceAutoRelease mix = mixSource();
		OBSSourceAutoRelease master = mix ? obs_source_get_filter_by_name(mix, kMasterFilter) : nullptr;
		updateFilter(master, "opacity", masterFrom_ + (masterTo_ - masterFrom_) * t);
		applyFadeAll();
		if (t >= 1.0) {
			masterTimer_->stop();
		}
	});
}

namespace {
bool channelUserVisible(obs_sceneitem_t *item);
}

ChannelManager::~ChannelManager()
{
	detach();
}

// --- State and lifecycle -----------------------------------------------------

MixerState ChannelManager::stateForSave()
{
	if (state_.configured) {
		for (int ch = 1; ch <= shownCount(); ++ch) {
			capturePlacement(ch);
		}
	}
	return state_;
}

void ChannelManager::setState(MixerState state)
{
	detach();
	state_ = std::move(state);
	const unsigned generation = ++generation_;
	// Sources may still be finishing their load; attach once the event loop
	// runs again.
	QMetaObject::invokeMethod(
		this,
		[this, generation] {
			if (generation == generation_) {
				attach();
			}
		},
		Qt::QueuedConnection);
	emit stateReplaced();
	emit structureChanged();
	emit snapshotsChanged();
}

bool ChannelManager::setSettings(const MixerSettings &settings, QString *error)
{
	QString problem;
	if (settings.mixScene != state_.settings.mixScene) {
		problem = mixSceneProblem(settings.mixScene);
	}
	// Channels coming into view get scenes; refuse to take over ones of the
	// same names that the mixer did not make (as setup does).
	if (problem.isEmpty() && state_.configured) {
		const int count = std::clamp(settings.channelCount, 1, kMaxChannels);
		const QStringList taken = takenChannelScenes(shownCount() + 1, count, true);
		if (!taken.isEmpty()) {
			problem = takeOverMessage(taken, "Rename or remove them to raise the channel count.");
		}
	}
	if (!problem.isEmpty()) {
		if (error) {
			*error = problem;
		}
		return false;
	}
	const bool countChanged = settings.channelCount != state_.settings.channelCount;
	state_.settings = settings;
	setChannelCount(state_, settings.channelCount);
	if (state_.configured) {
		ensureStructure();
		if (countChanged) {
			applyHiddenChannels();
		}
		watch();
	}
	edited();
	emit structureChanged();
	return true;
}

QStringList ChannelManager::takenChannelScenes(int first, int last, bool allowOwn) const
{
	QStringList taken;
	for (int ch = first; ch <= last; ++ch) {
		OBSSourceAutoRelease chSource = obs_get_source_by_name(channelSceneName(ch).c_str());
		OBSSourceAutoRelease fx = obs_get_source_by_name(channelFxSceneName(ch).c_str());
		if (allowOwn && ownChannelScenes(ch, chSource, fx)) {
			continue;
		}
		if (chSource) {
			taken << QString::fromStdString(channelSceneName(ch));
		}
		if (fx) {
			taken << QString::fromStdString(channelFxSceneName(ch));
		}
	}
	return taken;
}

QString ChannelManager::mixSceneProblem(const std::string &name) const
{
	const QString quoted = "\"" + QString::fromStdString(name) + "\"";
	if (name.empty()) {
		return "Choose a name for the mix scene.";
	}
	bool reserved = name == kLibrarySceneName;
	for (int ch = 1; ch <= kMaxChannels && !reserved; ++ch) {
		reserved = name == channelSceneName(ch) || name == channelFxSceneName(ch);
	}
	if (reserved) {
		return QString("%1 is the name of one of the mixer's own scenes. Choose another mix scene.").arg(quoted);
	}
	OBSSourceAutoRelease existing = obs_get_source_by_name(name.c_str());
	if (!existing) {
		return {};
	}
	if (!isScene(existing)) {
		return QString("A source named %1 exists and is not a scene. Choose another mix scene.").arg(quoted);
	}
	// The current mix scene of a set-up collection has the channels in it.
	const bool current = state_.configured && name == state_.settings.mixScene;
	if (!current && !sceneItems(obs_scene_from_source(existing)).empty()) {
		return QString("The scene %1 already has sources in it. Choose another mix scene, or empty that "
			       "scene.")
			.arg(quoted);
	}
	return {};
}

void ChannelManager::attach()
{
	attaching_ = true;
	lastCanvas_ = canvasSize();
	// Builds before the default became "VJ Mix" saved "Main Scene" in every
	// collection. Not set up, that is only kept while it could still be the
	// mix scene; once it has sources setup would refuse it.
	const bool migrated = !state_.configured && state_.settings.mixScene == "Main Scene" &&
			      !mixSceneProblem(state_.settings.mixScene).isEmpty();
	if (migrated) {
		state_.settings.mixScene = MixerSettings{}.mixScene;
	}
	if (state_.configured) {
		ensureStructure();
		watch();
		// The Master filter is the truth (MIDI may have moved it); keep the
		// saved level only if the filter is at zero, e.g. saved mid-blackout.
		OBSSourceAutoRelease mix = mixSource();
		OBSSourceAutoRelease master = mix ? obs_source_get_filter_by_name(mix, kMasterFilter) : nullptr;
		const double level = settingDouble(master, "opacity", state_.masterLevel);
		if (level > 0.0) {
			state_.masterLevel = level;
		} else {
			updateFilter(master, "opacity", state_.masterLevel);
		}
		applyFadeAll();
	}
	attaching_ = false;
	if (migrated) {
		edited(); // saved once, not redone on every load
	}
	emit structureChanged();
	emit controlsChanged();
	emit masterChanged();
}

void ChannelManager::detach()
{
	signals_.clear();
	for (auto &[channel, swap] : pendingSwaps_) {
		delete swap.timer;
	}
	pendingSwaps_.clear();
	masterTimer_->stop();
	blackout_ = false;
}

void ChannelManager::resetForCollectionChange()
{
	++generation_;
	cancelPendingLoads();
	saveTimer_->stop();
	detach();
	state_ = MixerState{};
	emit structureChanged();
	emit snapshotsChanged();
}

void ChannelManager::shutdown()
{
	++generation_;
	cancelPendingLoads();
	saveTimer_->stop();
	canvasTimer_->stop();
	detach();
}

void ChannelManager::edited()
{
	if (!attaching_) {
		saveTimer_->start();
	}
}

// --- Structure ---------------------------------------------------------------

bool ChannelManager::shaderFilterAvailable() const
{
	return obs_source_get_display_name(kShaderFilterId) != nullptr;
}

std::string ChannelManager::gridShaderPath() const
{
	if (!state_.settings.gridShader.empty()) {
		return state_.settings.gridShader;
	}
	return moduleDataPath("shaders/repeat-grid.shader").toStdString();
}

std::string ChannelManager::distortShaderPath() const
{
	if (!state_.settings.distortShader.empty()) {
		return state_.settings.distortShader;
	}
	obs_module_t *shaderFilter = obs_get_module("obs-shaderfilter");
	char *path = shaderFilter ? obs_find_module_file(shaderFilter, "examples/VHS.shader") : nullptr;
	std::string result = path ? path : "";
	bfree(path);
	return result;
}

bool ChannelManager::gridShaderFound() const
{
	const std::string path = gridShaderPath();
	return !path.empty() && QFileInfo::exists(QString::fromStdString(path));
}

bool ChannelManager::distortShaderFound() const
{
	const std::string path = distortShaderPath();
	return !path.empty() && QFileInfo::exists(QString::fromStdString(path));
}

void ChannelManager::ensureStructure()
{
	if (!state_.configured) {
		return;
	}
	setChannelCount(state_, state_.settings.channelCount);
	for (int ch = 1; ch <= shownCount(); ++ch) {
		ensureChannel(ch);
	}
	ensureLibrary();
	ensureMaster();
}

void ChannelManager::ensureChannel(int ch)
{
	// CH n FX: the source and the channel effects, applied in a fixed order.
	OBSSourceAutoRelease fx = ensureScene(channelFxSceneName(ch));
	if (!fx) {
		return;
	}
	markChannel(fx, ch);
	OBSDataAutoRelease noSettings = obs_data_create();
	// Off until wanted; first, so it keys the source before hue shifts it.
	ensureFilter(fx, kKeyFilter, kKeyFilterId, noSettings, false);
	OBSSourceAutoRelease key = keyFilter(ch); // one of another type keeps its place
	OBSSourceAutoRelease color = ensureFilter(fx, kColorFilter, kColorFilterId, noSettings, true);
	OBSSourceAutoRelease grid, distort;
	if (shaderFilterAvailable()) {
		if (gridShaderFound()) {
			OBSDataAutoRelease s = obs_data_create();
			obs_data_set_bool(s, "from_file", true);
			obs_data_set_string(s, "shader_file_name", gridShaderPath().c_str());
			obs_data_set_int(s, "gridWidth", 2);
			obs_data_set_int(s, "gridHeight", 2);
			grid = ensureFilter(fx, kGridFilter, kShaderFilterId, s, false);
			followShaderPath(ch, grid, gridShaderPath(), false);
		}
		if (distortShaderFound()) {
			OBSDataAutoRelease s = obs_data_create();
			obs_data_set_bool(s, "from_file", true);
			const std::string path = distortShaderPath();
			obs_data_set_string(s, "shader_file_name", path.c_str());
			setDistortSettings(s, 0.0, shaderHasThreshold(path));
			obs_data_set_double(s, "Alpha_Percentage", 100.0);
			distort = ensureFilter(fx, kDistortFilter, kShaderFilterId, s, false);
			followShaderPath(ch, distort, path, true);
		}
	}
	size_t position = 0;
	for (obs_source_t *f : {key.Get(), color.Get(), grid.Get(), distort.Get()}) {
		if (f) {
			placeFilter(fx, f, position++);
		}
	}

	// CH n: only the Opacity filter (the fader), always applied last.
	OBSSourceAutoRelease chSource = ensureScene(channelSceneName(ch));
	if (!chSource) {
		return;
	}
	OBSDataAutoRelease opaque = obs_data_create();
	obs_data_set_double(opaque, "opacity", 1.0);
	markChannel(chSource, ch);
	OBSSourceAutoRelease opacity = ensureFilter(chSource, kOpacityFilter, kColorFilterId, opaque, true);
	placeFilter(chSource, opacity, 0, true);

	obs_scene_t *chScene = obs_scene_from_source(chSource);
	if (!obs_scene_find_source(chScene, channelFxSceneName(ch).c_str())) {
		obs_scene_add(chScene, fx);
	}

	// The CH item in the mix scene.
	OBSSourceAutoRelease mix = mixSource();
	if (mix && !obs_scene_find_source(obs_scene_from_source(mix), channelSceneName(ch).c_str())) {
		obs_scene_add(obs_scene_from_source(mix), chSource);
	}

	// The assigned source, if the scene lost it (e.g. removed by hand).
	const std::string &uuid = state_.channels[(size_t)ch - 1].sourceUuid;
	if (!uuid.empty() && !loadedItem(ch)) {
		OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
		if (source) {
			obs_sceneitem_t *item = obs_scene_add(obs_scene_from_source(fx), source);
			if (item) {
				applyPlacement(item, uuid);
			}
		}
	}
}

void ChannelManager::ensureLibrary()
{
	OBSSourceAutoRelease library = ensureScene(kLibrarySceneName);
	if (!library) {
		return;
	}
	// Forget library entries whose source was deleted, unless a channel
	// still points at them (the lane shows them as missing).
	std::erase_if(state_.library, [this](const std::string &uuid) {
		OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
		if (source) {
			return false;
		}
		for (const Channel &c : state_.channels) {
			if (c.sourceUuid == uuid) {
				return false;
			}
		}
		return true;
	});
	for (const std::string &uuid : state_.library) {
		OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
		if (source) {
			addToLibraryScene(source);
		}
	}
}

void ChannelManager::addToLibraryScene(obs_source_t *source)
{
	OBSSourceAutoRelease library = sceneSource(kLibrarySceneName);
	if (!library || !source || isScene(source)) {
		// Scenes keep themselves alive; nesting them here could recurse.
		return;
	}
	obs_scene_t *scene = obs_scene_from_source(library);
	for (obs_sceneitem_t *item : sceneItems(scene)) {
		if (obs_sceneitem_get_source(item) == source) {
			return;
		}
	}
	// Hidden: the library only holds references; it never renders them.
	obs_sceneitem_t *item = obs_scene_add(scene, source);
	if (item) {
		obs_sceneitem_set_visible(item, false);
	}
}

void ChannelManager::ensureMaster()
{
	OBSSourceAutoRelease mix = mixSource();
	if (!mix) {
		return;
	}
	OBSDataAutoRelease full = obs_data_create();
	obs_data_set_double(full, "opacity", state_.masterLevel);
	OBSSourceAutoRelease master = ensureFilter(mix, kMasterFilter, kColorFilterId, full, true);
	placeFilter(mix, master, 0, true);

	// Shader blend modes: innermost, so Master fades the finished mix. It
	// does nothing (and costs nothing) until a channel uses one.
	OBSDataAutoRelease none = obs_data_create();
	OBSSourceAutoRelease compositor = ensureFilter(mix, kCompositorFilter, mixer::kCompositorFilterId, none, true);
	placeFilter(mix, compositor, 0);
}

OBSSourceAutoRelease ChannelManager::compositorFilter() const
{
	OBSSourceAutoRelease mix = mixSource();
	return mix ? OBSSourceAutoRelease(obs_source_get_filter_by_name(mix, kCompositorFilter))
		   : OBSSourceAutoRelease();
}

std::string ChannelManager::blendOf(int ch) const
{
	obs_sceneitem_t *item = mixItem(ch);
	if (!item) {
		return "normal";
	}
	OBSSourceAutoRelease compositor = compositorFilter();
	const std::string shader = mixer::compositorBlend(compositor, channelSceneName(ch).c_str());
	// A mode set on the item itself wins, as in the compositor.
	if (blend::isShader(shader) && obs_sceneitem_get_blending_mode(item) == OBS_BLEND_NORMAL) {
		return shader;
	}
	return blendName(obs_sceneitem_get_blending_mode(item));
}

void ChannelManager::applyHiddenChannels()
{
	// Channels beyond the count keep their scenes but leave the program.
	for (int ch = shownCount() + 1; ch <= (int)state_.channels.size(); ++ch) {
		if (obs_sceneitem_t *item = mixItem(ch)) {
			obs_sceneitem_set_visible(item, false);
		}
	}
}

void ChannelManager::watch()
{
	signals_.clear();
	auto connectSource = [this](obs_source_t *source, std::initializer_list<const char *> change,
				    std::initializer_list<const char *> structure) {
		if (!source) {
			return;
		}
		signal_handler_t *handler = obs_source_get_signal_handler(source);
		for (const char *signal : change) {
			signals_.emplace_back(handler, signal, &ChannelManager::onObsChange, this);
		}
		for (const char *signal : structure) {
			signals_.emplace_back(handler, signal, &ChannelManager::onObsStructure, this);
		}
	};

	for (int ch = 1; ch <= shownCount(); ++ch) {
		for (const char *name : {kKeyFilter, kColorFilter, kGridFilter, kDistortFilter, kOpacityFilter}) {
			OBSSourceAutoRelease f = filter(ch, name);
			// libobs emits "update" from obs_source_update, which is how
			// obs-midi-mg moves filters: MIDI shows up live in the dock.
			connectSource(f, {"update", "enable"}, {});
		}
		OBSSourceAutoRelease fx = sceneSource(channelFxSceneName(ch));
		connectSource(fx, {}, {"item_add", "item_remove", "filter_add", "filter_remove"});
		OBSSourceAutoRelease chSource = sceneSource(channelSceneName(ch));
		connectSource(chSource, {}, {"filter_add", "filter_remove", "rename"});
		OBSSourceAutoRelease loaded = loadedSource(ch);
		connectSource(loaded, {"media_play", "media_pause", "media_restart", "media_stopped", "media_ended"},
			      {"rename"});
	}

	OBSSourceAutoRelease mix = mixSource();
	connectSource(mix, {"item_visible"}, {"item_add", "item_remove", "reorder", "filter_add", "filter_remove",
					      "reorder_filters"});
	if (mix) {
		obs_source_enum_filters(
			mix,
			[](obs_source_t *, obs_source_t *f, void *param) {
				auto *self = static_cast<ChannelManager *>(param);
				signal_handler_t *handler = obs_source_get_signal_handler(f);
				self->signals_.emplace_back(handler, "update", &ChannelManager::onObsChange, self);
				self->signals_.emplace_back(handler, "enable", &ChannelManager::onObsChange, self);
			},
			this);
	}

	// Sources appearing, disappearing or being renamed change the library.
	signal_handler_t *global = obs_get_signal_handler();
	for (const char *signal : {"source_create", "source_destroy", "source_rename"}) {
		signals_.emplace_back(global, signal, &ChannelManager::onObsStructure, this);
	}
}

void ChannelManager::onObsChange(void *data, calldata_t *)
{
	static_cast<ChannelManager *>(data)->queueRefresh(false);
}

void ChannelManager::onObsStructure(void *data, calldata_t *)
{
	static_cast<ChannelManager *>(data)->queueRefresh(true);
}

void ChannelManager::queueRefresh(bool structure)
{
	// Any thread. Coalesces bursts (a fader sweep is dozens of updates)
	// into one refresh on the UI thread.
	if (structure) {
		structureQueued_ = true;
	}
	if (refreshQueued_.exchange(true)) {
		return;
	}
	const unsigned generation = generation_;
	QMetaObject::invokeMethod(
		this,
		[this, generation] {
			refreshQueued_ = false;
			if (generation != generation_) {
				return;
			}
			if (structureQueued_.exchange(false)) {
				watch();
				emit structureChanged();
			}
			if (!masterTimer_->isActive() && !blackout_) {
				OBSSourceAutoRelease mix = mixSource();
				OBSSourceAutoRelease master =
					mix ? obs_source_get_filter_by_name(mix, kMasterFilter) : nullptr;
				const double level = settingDouble(master, "opacity", state_.masterLevel);
				if (level != state_.masterLevel) {
					state_.masterLevel = level;
					edited();
				}
			}
			emit controlsChanged();
			emit masterChanged();
		},
		Qt::QueuedConnection);
}

// --- Lookup ------------------------------------------------------------------

OBSSourceAutoRelease ChannelManager::sceneSource(const std::string &name) const
{
	OBSSourceAutoRelease source = obs_get_source_by_name(name.c_str());
	return isScene(source) ? std::move(source) : nullptr;
}

OBSSourceAutoRelease ChannelManager::mixSource() const
{
	return sceneSource(state_.settings.mixScene);
}

OBSSourceAutoRelease ChannelManager::filter(int ch, const char *name) const
{
	const bool onChannel = strcmp(name, kOpacityFilter) == 0;
	OBSSourceAutoRelease scene = sceneSource(onChannel ? channelSceneName(ch) : channelFxSceneName(ch));
	return scene ? obs_source_get_filter_by_name(scene, name) : nullptr;
}

// The Chroma Key filter, only when it really is one: a filter of another type
// under the same name is left alone.
OBSSourceAutoRelease ChannelManager::keyFilter(int ch) const
{
	OBSSourceAutoRelease f = filter(ch, kKeyFilter);
	if (f && strcmp(obs_source_get_unversioned_id(f), "chroma_key_filter") != 0) {
		return nullptr;
	}
	return f;
}

obs_sceneitem_t *ChannelManager::mixItem(int ch) const
{
	OBSSourceAutoRelease mix = mixSource();
	return mix ? obs_scene_find_source(obs_scene_from_source(mix), channelSceneName(ch).c_str()) : nullptr;
}

obs_sceneitem_t *ChannelManager::loadedItem(int ch) const
{
	if (ch < 1 || ch > (int)state_.channels.size()) {
		return nullptr;
	}
	const std::string &uuid = state_.channels[(size_t)ch - 1].sourceUuid;
	OBSSourceAutoRelease fx = sceneSource(channelFxSceneName(ch));
	if (uuid.empty() || !fx) {
		return nullptr;
	}
	// The topmost item of the source, preferring visible ones. During a
	// crossfade the outgoing item is skipped; the incoming one is above it.
	auto pending = pendingSwaps_.find(ch);
	const int64_t outgoing = pending != pendingSwaps_.end() ? pending->second.outgoingItem : -1;
	obs_sceneitem_t *visible = nullptr;
	obs_sceneitem_t *any = nullptr;
	for (obs_sceneitem_t *item : sceneItems(obs_scene_from_source(fx))) {
		if (uuidOf(obs_sceneitem_get_source(item)) != uuid || obs_sceneitem_get_id(item) == outgoing) {
			continue;
		}
		any = item;
		if (obs_sceneitem_visible(item)) {
			visible = item;
		}
	}
	return visible ? visible : any;
}

OBSSourceAutoRelease ChannelManager::loadedSource(int ch) const
{
	if (ch < 1 || ch > (int)state_.channels.size() || state_.channels[(size_t)ch - 1].sourceUuid.empty()) {
		return nullptr;
	}
	return obs_get_source_by_uuid(state_.channels[(size_t)ch - 1].sourceUuid.c_str());
}

OBSSource ChannelManager::previewSource(int ch) const
{
	OBSSourceAutoRelease fx = sceneSource(channelFxSceneName(ch));
	return fx.Get();
}

OBSSource ChannelManager::keySampleSource(int ch) const
{
	OBSSourceAutoRelease source = loadedSource(ch);
	return source.Get();
}

void ChannelManager::updateFilter(obs_source_t *f, const char *key, double value, bool integer)
{
	if (!f) {
		return;
	}
	OBSDataAutoRelease changes = obs_data_create();
	if (integer) {
		obs_data_set_int(changes, key, (long long)std::lround(value));
	} else {
		obs_data_set_double(changes, key, value);
	}
	obs_source_update(f, changes);
}

// --- Canvas and placement ----------------------------------------------------

QSize ChannelManager::canvasSize() const
{
	obs_video_info ovi;
	if (obs_get_video_info(&ovi) && ovi.base_width && ovi.base_height) {
		return QSize((int)ovi.base_width, (int)ovi.base_height);
	}
	return {};
}

CanvasSize ChannelManager::canvas() const
{
	const QSize size = canvasSize();
	return {(double)size.width(), (double)size.height()};
}

void ChannelManager::checkCanvas()
{
	const QSize size = canvasSize();
	if (size.isEmpty() || size == lastCanvas_) {
		return;
	}
	lastCanvas_ = size;
	if (state_.configured) {
		refitAll();
	}
	emit canvasChanged(size);
}

void ChannelManager::refitAll()
{
	// libobs already keeps free placements relative to the canvas; fit
	// modes need their bounds re-applied to cover the new canvas.
	for (int ch = 1; ch <= shownCount(); ++ch) {
		obs_sceneitem_t *item = loadedItem(ch);
		const auto placement = recallPlacement(state_, state_.channels[(size_t)ch - 1].sourceUuid);
		if (item && placement && placement->fit != FitMode::Free) {
			setItemTransform(item, fitTransform(placement->fit, canvas(), itemTransform(item)));
		}
	}
}

void ChannelManager::capturePlacement(int ch)
{
	obs_sceneitem_t *item = loadedItem(ch);
	if (!item) {
		return;
	}
	const std::string &uuid = state_.channels[(size_t)ch - 1].sourceUuid;
	const PixelTransform t = itemTransform(item);
	// A fit mode survives only while the item still has its transform;
	// once moved by hand, the placement is free.
	FitMode fit = FitMode::Free;
	if (auto stored = recallPlacement(state_, uuid); stored && stored->fit != FitMode::Free &&
							   sameFit(t, fitTransform(stored->fit, canvas(), t))) {
		fit = stored->fit;
	}
	rememberPlacement(state_, uuid, placementFromPixels(t, canvas(), fit));
}

void ChannelManager::applyPlacement(obs_sceneitem_t *item, const std::string &uuid)
{
	SourcePlacement fallback;
	fallback.fit = state_.settings.defaultFit;
	const SourcePlacement placement = recallPlacement(state_, uuid).value_or(fallback);
	setItemTransform(item, placementToPixels(placement, canvas()));
}

// --- Setup -------------------------------------------------------------------

bool ChannelManager::setUp(QString *report)
{
	if (state_.configured) {
		*report = "This collection is already set up.";
		return false;
	}

	// Nothing existing is removed or changed: the mixer adds its own mix
	// scene, channels and library next to whatever the collection has. The
	// channel and library scenes would be taken over (given filters and
	// items) if they existed, so refuse instead.
	QStringList taken;
	if (OBSSourceAutoRelease library = obs_get_source_by_name(kLibrarySceneName)) {
		taken << kLibrarySceneName;
	}
	taken << takenChannelScenes(1, std::clamp(state_.settings.channelCount, 1, kMaxChannels), false);
	if (!taken.isEmpty()) {
		*report = takeOverMessage(taken, "Rename or remove them, or set up in a new scene collection.");
		return false;
	}
	if (const QString problem = mixSceneProblem(state_.settings.mixScene); !problem.isEmpty()) {
		*report = problem + " (Settings)";
		return false;
	}

	const QString name = QString::fromStdString(state_.settings.mixScene);
	OBSSourceAutoRelease mix = ensureScene(state_.settings.mixScene);
	if (!mix) {
		*report = QString("Could not create the mix scene \"%1\".").arg(name);
		return false;
	}
	// Never put the empty mix scene on the program: it may be going out
	// to a projector or output window, which OBS cannot tell us about. In
	// studio mode it goes to the preview, which is off air.
	const bool studio = obs_frontend_preview_program_mode_active();
	if (studio) {
		obs_frontend_set_current_preview_scene(mix);
	}
	OBSSourceAutoRelease program = obs_frontend_get_current_scene();
	const bool onProgram = program == mix;

	state_.configured = true;
	setChannelCount(state_, state_.settings.channelCount);
	ensureStructure();
	watch();
	edited();
	emit structureChanged();
	emit controlsChanged();
	*report = QString("Created %1 empty channels in \"%2\".").arg(shownCount()).arg(name);
	if (onProgram) {
		report->append("\nIt was already the program scene; the channels are empty, so the output does "
			       "not change until you load sources.");
	} else {
		report->append(studio ? "\nIt is in the studio mode preview; transition to put it on air."
				      : "\nThe program was not changed; switch to the mix scene when you are ready.");
	}
	return true;
}

// --- Channels ----------------------------------------------------------------

int ChannelManager::shownCount() const
{
	return std::min((int)state_.channels.size(), state_.settings.channelCount);
}

std::vector<int> ChannelManager::laneOrder() const
{
	std::vector<int> order;
	std::vector<bool> seen((size_t)shownCount() + 1, false);
	OBSSourceAutoRelease mix = mixSource();
	if (mix) {
		for (obs_sceneitem_t *item : sceneItems(obs_scene_from_source(mix))) {
			const char *name = obs_source_get_name(obs_sceneitem_get_source(item));
			for (int ch = 1; ch <= shownCount(); ++ch) {
				if (!seen[(size_t)ch] && channelSceneName(ch) == name) {
					order.push_back(ch);
					seen[(size_t)ch] = true;
				}
			}
		}
	}
	for (int ch = 1; ch <= shownCount(); ++ch) {
		if (!seen[(size_t)ch]) {
			order.push_back(ch);
		}
	}
	return order;
}

ChannelControls ChannelManager::controls(int ch) const
{
	ChannelControls c;
	c.number = ch;
	if (ch < 1 || ch > (int)state_.channels.size()) {
		return c;
	}
	const Channel &channel = state_.channels[(size_t)ch - 1];
	c.sourceUuid = channel.sourceUuid;
	c.transitionIsDefault = channel.transitionMs < 0;
	c.transitionMs = c.transitionIsDefault ? state_.settings.transitionMs : channel.transitionMs;
	if (auto placement = recallPlacement(state_, channel.sourceUuid)) {
		c.fit = placement->fit;
	}

	OBSSourceAutoRelease fx = sceneSource(channelFxSceneName(ch));
	OBSSourceAutoRelease chSource = sceneSource(channelSceneName(ch));
	c.exists = fx && chSource;

	OBSSourceAutoRelease source = loadedSource(ch);
	if (source) {
		c.sourceName = QString::fromUtf8(obs_source_get_name(source));
		if (obs_source_get_output_flags(source) & OBS_SOURCE_CONTROLLABLE_MEDIA) {
			c.media = true;
			c.mediaState = obs_source_media_get_state(source);
		}
		if (strcmp(obs_source_get_unversioned_id(source), "ffmpeg_source") == 0) {
			c.hasSpeed = true;
			c.speed = settingDouble(source, "speed_percent", 100.0);
		}
	} else if (!channel.sourceUuid.empty()) {
		c.sourceMissing = true;
	}

	OBSSourceAutoRelease opacity = filter(ch, kOpacityFilter);
	c.opacity = settingDouble(opacity, "opacity", 1.0);
	OBSSourceAutoRelease color = filter(ch, kColorFilter);
	c.hue = settingDouble(color, "hue_shift", 0.0);

	const bool shaders = shaderFilterAvailable();
	OBSSourceAutoRelease grid = filter(ch, kGridFilter);
	c.gridAvailable = shaders && grid;
	if (grid) {
		c.gridEnabled = obs_source_enabled(grid);
		c.gridWidth = (int)settingDouble(grid, "gridWidth", 2);
		c.gridHeight = (int)settingDouble(grid, "gridHeight", 2);
	}
	OBSSourceAutoRelease distort = filter(ch, kDistortFilter);
	c.distortAvailable = shaders && distort;
	if (distort) {
		c.distortEnabled = obs_source_enabled(distort);
		c.distortAmount = distortAmountOf(distort);
	}
	OBSSourceAutoRelease key = keyFilter(ch);
	c.keyAvailable = key;
	if (c.keyAvailable) {
		c.keyEnabled = obs_source_enabled(key);
		OBSDataAutoRelease settings = obs_source_get_settings(key);
		c.keyColorType = obs_data_get_string(settings, "key_color_type");
		c.keyColor = keyPresetColor(c.keyColorType.c_str(), (uint32_t)obs_data_get_int(settings, "key_color"));
		c.keySimilarity = (int)obs_data_get_int(settings, "similarity");
		c.keySmoothness = (int)obs_data_get_int(settings, "smoothness");
		c.keySpill = (int)obs_data_get_int(settings, "spill");
	}

	if (obs_sceneitem_t *item = mixItem(ch)) {
		c.inMix = true;
		c.visible = channelUserVisible(item);
		c.blend = blendOf(ch);
	}
	return c;
}

void ChannelManager::assign(int ch, const std::string &uuid)
{
	if (!state_.configured || ch < 1 || ch > shownCount()) {
		return;
	}
	// Loaded now: a load waiting for its boundary is overtaken.
	cancelPendingLoad(ch);
	finishPendingSwap(ch);
	if (state_.channels[(size_t)ch - 1].sourceUuid == uuid && (uuid.empty() || loadedItem(ch))) {
		return;
	}
	OBSSourceAutoRelease fx = sceneSource(channelFxSceneName(ch));
	if (!fx) {
		ensureChannel(ch);
		fx = sceneSource(channelFxSceneName(ch));
		if (!fx) {
			return;
		}
	}
	obs_scene_t *scene = obs_scene_from_source(fx);

	// Save the outgoing source's transform before it leaves.
	capturePlacement(ch);
	obs_sceneitem_t *outgoing = loadedItem(ch);

	OBSSourceAutoRelease source = uuid.empty() ? nullptr : obs_get_source_by_uuid(uuid.c_str());
	if (!uuid.empty() && !source) {
		return;
	}
	pm::assign(state_, ch, uuid);
	if (source) {
		addToLibraryScene(source);
	}

	const Channel &channel = state_.channels[(size_t)ch - 1];
	const int ms = channel.transitionMs < 0 ? state_.settings.transitionMs : channel.transitionMs;
	auto fade = [ms](obs_sceneitem_t *item, bool show) {
		OBSSourceAutoRelease transition = obs_source_create_private("fade_transition", "VJ Mixer fade", nullptr);
		obs_sceneitem_set_transition(item, show, transition);
		obs_sceneitem_set_transition_duration(item, show, (uint32_t)ms);
	};

	if (source) {
		// Add hidden in one atomic step, so no frame shows it before its
		// placement and fade are set.
		struct Add {
			obs_source_t *source;
			obs_sceneitem_t *item;
			bool hidden;
		} add{source, nullptr, ms > 0};
		obs_scene_atomic_update(
			scene,
			[](void *param, obs_scene_t *s) {
				auto *a = static_cast<Add *>(param);
				a->item = obs_scene_add(s, a->source);
				if (a->item && a->hidden) {
					obs_sceneitem_set_visible(a->item, false);
				}
			},
			&add);
		if (!add.item) {
			// obs_scene_add refuses sources that would nest recursively.
			pm::assign(state_, ch, {});
			blog(LOG_WARNING, "[vj-mixer] could not load \"%s\" into CH %d", obs_source_get_name(source),
			     ch);
		} else {
			applyPlacement(add.item, uuid);
			if (ms > 0) {
				// Above the outgoing item, fading in.
				fade(add.item, true);
				obs_sceneitem_set_visible(add.item, true);
			}
		}
	}

	if (outgoing) {
		if (ms > 0) {
			fade(outgoing, false);
			obs_sceneitem_set_visible(outgoing, false);
			PendingSwap swap;
			swap.outgoingItem = obs_sceneitem_get_id(outgoing);
			swap.timer = new QTimer(this);
			swap.timer->setSingleShot(true);
			connect(swap.timer, &QTimer::timeout, this, [this, ch] { finishPendingSwap(ch); });
			swap.timer->start(ms + 100);
			pendingSwaps_[ch] = swap;
		} else {
			obs_sceneitem_remove(outgoing);
		}
	}

	watch(); // the loaded source's media signals
	edited();
	emit structureChanged();
	emit controlsChanged();
}

void ChannelManager::finishPendingSwap(int ch)
{
	auto it = pendingSwaps_.find(ch);
	if (it == pendingSwaps_.end()) {
		return;
	}
	const int64_t id = it->second.outgoingItem;
	it->second.timer->deleteLater();
	pendingSwaps_.erase(it);
	OBSSourceAutoRelease fx = sceneSource(channelFxSceneName(ch));
	if (fx) {
		if (obs_sceneitem_t *item = obs_scene_find_sceneitem_by_id(obs_scene_from_source(fx), id)) {
			obs_sceneitem_remove(item);
		}
	}
}

void ChannelManager::clearChannel(int ch)
{
	cancelPendingLoad(ch);
	assign(ch, {});
}

// --- Quantized loads ---------------------------------------------------------

namespace {

// A pre-rolled clip shows within this long or is loaded as it is.
constexpr uint64_t kPrerollTimeoutNs = 3'000'000'000ull;
constexpr int kReadyPollMs = 10;

bool isClipSource(obs_source_t *source)
{
	const char *id = source ? obs_source_get_unversioned_id(source) : nullptr;
	return id && std::strcmp(id, kClipSourceId) == 0;
}

bool clipReady(obs_source_t *source)
{
	calldata_t data;
	calldata_init(&data);
	bool ready = true; // a clip without the proc: nothing to wait for
	if (proc_handler_call(obs_source_get_proc_handler(source), "is_ready", &data)) {
		ready = calldata_bool(&data, "ready");
	}
	calldata_free(&data);
	return ready;
}

} // namespace

void ChannelManager::load(int ch, const std::string &uuid)
{
	if (!state_.configured || ch < 1 || ch > shownCount()) {
		return;
	}
	cancelPendingLoad(ch);
	if (state_.channels[(size_t)ch - 1].sourceUuid == uuid && (uuid.empty() || loadedItem(ch))) {
		return;
	}
	OBSSourceAutoRelease source = uuid.empty() ? nullptr : obs_get_source_by_uuid(uuid.c_str());
	tempo::Service *tempo = tempo::Service::instance();
	const tempo::Service::LaunchPoint launch = tempo ? tempo->nextLaunch() : tempo::Service::LaunchPoint{};

	PendingLoad pending;
	pending.uuid = uuid;
	pending.dueNs = launch.ns ? launch.ns : os_gettime_ns();
	// On air, or seen in another channel (even one only in the studio
	// preview or a lane preview), a clip is left alone: a relaunch would
	// jump it there.
	const bool seenElsewhere = source && obs_source_showing(source) && !channelsWithSource(uuid).empty();
	if (source && isClipSource(source) && !obs_source_active(source) && !seenElsewhere) {
		// Showing opens the clip's frames now, so it is playing from the
		// boundary on.
		obs_source_inc_showing(source);
		pending.preroll = source.Get();
		if (tempo) {
			calldata_t data;
			calldata_init(&data);
			calldata_set_float(&data, "beat", launch.beat);
			proc_handler_call(obs_source_get_proc_handler(source), "launch_at", &data);
			calldata_free(&data);
		}
	} else if (launch.ms <= 0) {
		assign(ch, uuid);
		return;
	}

	pending.timer = new QTimer(this);
	pending.timer->setSingleShot(true);
	pending.timer->setTimerType(Qt::PreciseTimer);
	const unsigned generation = generation_;
	connect(pending.timer, &QTimer::timeout, this, [this, ch, generation] {
		if (generation == generation_) {
			checkPendingLoad(ch);
		}
	});
	pending.timer->start(std::max(0, launch.ms));
	pendingLoads_[ch] = std::move(pending);
	emit pendingLoadsChanged();
}

void ChannelManager::checkPendingLoad(int ch)
{
	auto it = pendingLoads_.find(ch);
	if (it == pendingLoads_.end()) {
		return;
	}
	PendingLoad &pending = it->second;
	const uint64_t now = os_gettime_ns();
	if (now + 2'000'000ull < pending.dueNs) {
		// The timer woke early (it counts milliseconds).
		pending.timer->start((int)((pending.dueNs - now) / 1'000'000ull));
		return;
	}
	if (pending.preroll && !clipReady(pending.preroll) && now < pending.dueNs + kPrerollTimeoutNs) {
		pending.timer->start(kReadyPollMs);
		return;
	}
	const std::string uuid = pending.uuid;
	OBSSource preroll = pending.preroll;
	pending.timer->deleteLater();
	pendingLoads_.erase(it);
	assign(ch, uuid);
	// Released after the swap, so a clip shown by the channel never hides
	// in between.
	if (preroll) {
		obs_source_dec_showing(preroll);
	}
	emit pendingLoadsChanged();
}

void ChannelManager::cancelPendingLoad(int ch)
{
	auto it = pendingLoads_.find(ch);
	if (it == pendingLoads_.end()) {
		return;
	}
	if (it->second.preroll) {
		obs_source_dec_showing(it->second.preroll);
	}
	delete it->second.timer;
	pendingLoads_.erase(it);
	emit pendingLoadsChanged();
}

void ChannelManager::cancelPendingLoads()
{
	while (!pendingLoads_.empty()) {
		cancelPendingLoad(pendingLoads_.begin()->first);
	}
}

std::map<int, std::string> ChannelManager::pendingLoads() const
{
	std::map<int, std::string> loads;
	for (const auto &[ch, pending] : pendingLoads_) {
		loads[ch] = pending.uuid;
	}
	return loads;
}

namespace {
constexpr const char *kFadeHidden = "pm_fade_hidden";

// The channel's own visible state: shown, or hidden only because it is faded
// out (flagged in the item's private settings, which the scene file keeps).
bool channelUserVisible(obs_sceneitem_t *item)
{
	if (obs_sceneitem_visible(item)) {
		return true;
	}
	OBSDataAutoRelease priv = obs_sceneitem_get_private_settings(item);
	return obs_data_get_bool(priv, kFadeHidden);
}
} // namespace

double ChannelManager::masterOpacity() const
{
	OBSSourceAutoRelease mix = mixSource();
	OBSSourceAutoRelease master = mix ? obs_source_get_filter_by_name(mix, kMasterFilter) : nullptr;
	return settingDouble(master, "opacity", state_.masterLevel);
}

void ChannelManager::applyFade(int ch, int userVisible)
{
	obs_sceneitem_t *item = mixItem(ch);
	if (!item) {
		return;
	}
	const bool user = userVisible >= 0 ? userVisible != 0 : channelUserVisible(item);
	OBSSourceAutoRelease f = filter(ch, kOpacityFilter);
	const bool faded = settingDouble(f, "opacity", 1.0) <= 0.0 || masterOpacity() <= 0.0;
	OBSDataAutoRelease priv = obs_sceneitem_get_private_settings(item);
	obs_data_set_bool(priv, kFadeHidden, user && faded);
	if (obs_sceneitem_visible(item) != (user && !faded)) {
		obs_sceneitem_set_visible(item, user && !faded);
	}
}

void ChannelManager::applyFadeAll()
{
	for (int ch = 1; ch <= shownCount(); ++ch) {
		applyFade(ch);
	}
}

void ChannelManager::setOpacity(int ch, double opacity)
{
	OBSSourceAutoRelease f = filter(ch, kOpacityFilter);
	updateFilter(f, "opacity", std::clamp(opacity, 0.0, 1.0));
	applyFade(ch);
}

void ChannelManager::setVisible(int ch, bool visible)
{
	applyFade(ch, visible ? 1 : 0);
}

void ChannelManager::setHue(int ch, double hue)
{
	OBSSourceAutoRelease f = filter(ch, kColorFilter);
	updateFilter(f, "hue_shift", std::clamp(hue, -180.0, 180.0));
}

void ChannelManager::setGridEnabled(int ch, bool enabled)
{
	OBSSourceAutoRelease f = filter(ch, kGridFilter);
	if (f) {
		obs_source_set_enabled(f, enabled);
	}
}

void ChannelManager::setGridSize(int ch, int width, int height)
{
	OBSSourceAutoRelease f = filter(ch, kGridFilter);
	if (!f) {
		return;
	}
	OBSDataAutoRelease changes = obs_data_create();
	obs_data_set_int(changes, "gridWidth", std::clamp(width, 1, 32));
	obs_data_set_int(changes, "gridHeight", std::clamp(height, 1, 32));
	obs_source_update(f, changes);
}

void ChannelManager::setDistortEnabled(int ch, bool enabled)
{
	OBSSourceAutoRelease f = filter(ch, kDistortFilter);
	if (f) {
		obs_source_set_enabled(f, enabled);
	}
}

void ChannelManager::setDistortAmount(int ch, double amount)
{
	OBSSourceAutoRelease f = filter(ch, kDistortFilter);
	if (!f) {
		return;
	}
	OBSDataAutoRelease settings = obs_source_get_settings(f);
	OBSDataAutoRelease changes = obs_data_create();
	setDistortSettings(changes, std::clamp(amount, 0.0, 100.0),
			   shaderHasThreshold(obs_data_get_string(settings, "shader_file_name")));
	obs_source_update(f, changes);
}

void ChannelManager::setKeyEnabled(int ch, bool enabled)
{
	OBSSourceAutoRelease f = keyFilter(ch);
	if (f) {
		obs_source_set_enabled(f, enabled);
	}
}

void ChannelManager::setKeyPreset(int ch, const std::string &type)
{
	OBSSourceAutoRelease f = keyFilter(ch);
	if (!f) {
		return;
	}
	OBSDataAutoRelease changes = obs_data_create();
	obs_data_set_string(changes, "key_color_type", type.c_str());
	obs_source_update(f, changes);
}

void ChannelManager::setKeyColor(int ch, uint32_t color)
{
	OBSSourceAutoRelease f = keyFilter(ch);
	if (!f) {
		return;
	}
	OBSDataAutoRelease changes = obs_data_create();
	obs_data_set_string(changes, "key_color_type", "custom");
	obs_data_set_int(changes, "key_color", 0xFF000000 | (color & 0xFFFFFF));
	obs_source_update(f, changes);
}

void ChannelManager::setKeySimilarity(int ch, int value)
{
	OBSSourceAutoRelease f = keyFilter(ch);
	updateFilter(f, "similarity", std::clamp(value, 1, 1000), true);
}

void ChannelManager::setKeySmoothness(int ch, int value)
{
	OBSSourceAutoRelease f = keyFilter(ch);
	updateFilter(f, "smoothness", std::clamp(value, 1, 1000), true);
}

void ChannelManager::setKeySpill(int ch, int value)
{
	OBSSourceAutoRelease f = keyFilter(ch);
	updateFilter(f, "spill", std::clamp(value, 1, 1000), true);
}

void ChannelManager::setBlend(int ch, const std::string &mode)
{
	if (obs_sceneitem_t *item = mixItem(ch)) {
		// A shader mode lives in the compositor; the scene item stays
		// Normal, which is also what a collection opened without the
		// plugin shows. Unknown names (a newer version's) are Normal.
		const bool shader = blend::isShader(mode);
		OBSSourceAutoRelease compositor = compositorFilter();
		mixer::setCompositorBlend(compositor, channelSceneName(ch).c_str(), shader ? mode.c_str() : "");
		obs_sceneitem_set_blending_mode(item, shader ? OBS_BLEND_NORMAL : blendType(mode));
		emit controlsChanged();
	}
}

void ChannelManager::setTransitionMs(int ch, int ms)
{
	if (ch < 1 || ch > (int)state_.channels.size()) {
		return;
	}
	state_.channels[(size_t)ch - 1].transitionMs = std::max(-1, ms);
	edited();
	emit controlsChanged();
}

void ChannelManager::cycleFit(int ch)
{
	switch (controls(ch).fit) {
	case FitMode::Fit:
		setFit(ch, FitMode::Fill);
		break;
	case FitMode::Fill:
		setFit(ch, FitMode::Stretch);
		break;
	default:
		setFit(ch, FitMode::Fit);
		break;
	}
}

void ChannelManager::resetPlacement(int ch)
{
	obs_sceneitem_t *item = loadedItem(ch);
	if (!item) {
		return;
	}
	const FitMode fit = state_.settings.defaultFit;
	const PixelTransform t = fitTransform(fit, canvas(), PixelTransform{}); // no crop
	setItemTransform(item, t);
	rememberPlacement(state_, state_.channels[(size_t)ch - 1].sourceUuid, placementFromPixels(t, canvas(), fit));
	edited();
	emit controlsChanged();
}

void ChannelManager::stepSource(int ch, int direction)
{
	const std::vector<OBSSource> sources = librarySources();
	if (sources.empty() || ch < 1 || ch > shownCount()) {
		return;
	}
	const std::string &current = state_.channels[(size_t)ch - 1].sourceUuid;
	int index = -1;
	for (size_t i = 0; i < sources.size(); ++i) {
		if (current == obs_source_get_uuid(sources[i])) {
			index = (int)i;
		}
	}
	const int count = (int)sources.size();
	const int next = index < 0 ? (direction > 0 ? 0 : count - 1) : ((index + direction) % count + count) % count;
	assign(ch, obs_source_get_uuid(sources[(size_t)next]));
}

void ChannelManager::setFit(int ch, FitMode fit)
{
	obs_sceneitem_t *item = loadedItem(ch);
	if (!item) {
		return;
	}
	const std::string &uuid = state_.channels[(size_t)ch - 1].sourceUuid;
	const PixelTransform t = fitTransform(fit, canvas(), itemTransform(item));
	if (fit != FitMode::Free) {
		setItemTransform(item, t);
	}
	rememberPlacement(state_, uuid, placementFromPixels(itemTransform(item), canvas(), fit));
	edited();
	emit controlsChanged();
}

void ChannelManager::openChannelFilters(int ch)
{
	OBSSourceAutoRelease fx = sceneSource(channelFxSceneName(ch));
	if (fx) {
		obs_frontend_open_source_filters(fx);
	}
}

void ChannelManager::openSourceFilters(int ch)
{
	OBSSourceAutoRelease source = loadedSource(ch);
	if (source) {
		obs_frontend_open_source_filters(source);
	}
}

void ChannelManager::mediaPlayPause(int ch)
{
	OBSSourceAutoRelease source = loadedSource(ch);
	if (!source) {
		return;
	}
	const obs_media_state s = obs_source_media_get_state(source);
	if (s == OBS_MEDIA_STATE_STOPPED || s == OBS_MEDIA_STATE_ENDED) {
		obs_source_media_restart(source);
	} else {
		obs_source_media_play_pause(source, s == OBS_MEDIA_STATE_PLAYING);
	}
}

void ChannelManager::mediaRestart(int ch)
{
	OBSSourceAutoRelease source = loadedSource(ch);
	if (source) {
		obs_source_media_restart(source);
	}
}

void ChannelManager::mediaPrevious(int ch)
{
	OBSSourceAutoRelease source = loadedSource(ch);
	if (source) {
		obs_source_media_previous(source);
	}
}

void ChannelManager::mediaNext(int ch)
{
	OBSSourceAutoRelease source = loadedSource(ch);
	if (source) {
		obs_source_media_next(source);
	}
}

void ChannelManager::setSpeed(int ch, double percent)
{
	OBSSourceAutoRelease source = loadedSource(ch);
	if (source) {
		OBSDataAutoRelease changes = obs_data_create();
		obs_data_set_int(changes, "speed_percent", std::clamp((int)std::lround(percent), 1, 200));
		obs_source_update(source, changes);
	}
}

// --- Library -----------------------------------------------------------------

namespace {

void sortByName(std::vector<OBSSource> &sources)
{
	std::sort(sources.begin(), sources.end(), [](const OBSSource &a, const OBSSource &b) {
		return QString::localeAwareCompare(obs_source_get_name(a), obs_source_get_name(b)) < 0;
	});
}

struct UseSearch {
	obs_source_t *source;
	bool used = false;
};

bool findInScene(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	auto *search = static_cast<UseSearch *>(param);
	if (obs_sceneitem_get_source(item) == search->source) {
		search->used = true;
	}
	return !search->used;
}

} // namespace

bool ChannelManager::ownScene(const std::string &name) const
{
	if (name == kLibrarySceneName || name == state_.settings.mixScene) {
		return true;
	}
	for (int ch = 1; ch <= (int)state_.channels.size(); ++ch) {
		if (name == channelSceneName(ch) || name == channelFxSceneName(ch)) {
			return true;
		}
	}
	return false;
}

std::vector<OBSSource> ChannelManager::librarySources() const
{
	std::vector<OBSSource> sources;
	for (const std::string &uuid : state_.library) {
		OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
		if (source) {
			sources.emplace_back(source.Get());
		}
	}
	sortByName(sources);
	return sources;
}

std::vector<OBSSource> ChannelManager::addableSources() const
{
	std::vector<OBSSource> sources;
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			if (obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO) {
				static_cast<std::vector<OBSSource> *>(param)->emplace_back(source);
			}
			return true;
		},
		&sources);
	obs_enum_scenes(
		[](void *param, obs_source_t *source) {
			if (!obs_source_is_group(source)) {
				static_cast<std::vector<OBSSource> *>(param)->emplace_back(source);
			}
			return true;
		},
		&sources);
	std::erase_if(sources, [this](const OBSSource &source) {
		return inLibrary(obs_source_get_uuid(source)) ||
		       (isScene(source) && ownScene(obs_source_get_name(source)));
	});
	sortByName(sources);
	return sources;
}

bool ChannelManager::inLibrary(const std::string &uuid) const
{
	return std::find(state_.library.begin(), state_.library.end(), uuid) != state_.library.end();
}

void ChannelManager::addToLibrary(obs_source_t *source)
{
	if (!state_.configured || !source || (isScene(source) && ownScene(obs_source_get_name(source)))) {
		return;
	}
	const std::string uuid = uuidOf(source);
	if (!inLibrary(uuid)) {
		// New to the library: start at the full output, not wherever it
		// sat before it was removed.
		state_.placements.erase(uuid);
	}
	pm::addToLibrary(state_, uuid);
	addToLibraryScene(source);
	edited();
	emit structureChanged();
}

std::string ChannelManager::uniqueSourceName(const std::string &base)
{
	std::string name = base;
	for (int n = 2;; ++n) {
		OBSSourceAutoRelease existing = obs_get_source_by_name(name.c_str());
		if (!existing) {
			return name;
		}
		name = base + " " + std::to_string(n);
	}
}

OBSSource ChannelManager::createSource(const char *type, const std::string &name)
{
	if (!state_.configured) {
		return nullptr;
	}
	OBSSourceAutoRelease source = obs_source_create(type, uniqueSourceName(name).c_str(), nullptr, nullptr);
	if (!source) {
		return nullptr;
	}
	// The library scene holds the only reference once ours is released.
	addToLibrary(source);
	obs_frontend_open_source_properties(source);
	return source.Get();
}

QString ChannelManager::clipFile(obs_source_t *source)
{
	if (!isClipSource(source)) {
		return {};
	}
	OBSDataAutoRelease settings = obs_source_get_settings(source);
	const char *file = obs_data_get_string(settings, "file");
	return file && *file ? QFileInfo(QString::fromUtf8(file)).absoluteFilePath() : QString();
}

OBSSource ChannelManager::clipSourceFor(const QString &path) const
{
	const QString wanted = QFileInfo(path).absoluteFilePath();
#if defined(_WIN32) || defined(__APPLE__)
	const Qt::CaseSensitivity cs = Qt::CaseInsensitive;
#else
	const Qt::CaseSensitivity cs = Qt::CaseSensitive;
#endif
	for (const OBSSource &source : librarySources()) {
		const QString file = clipFile(source);
		if (!file.isEmpty() && file.compare(wanted, cs) == 0) {
			return source;
		}
	}
	return nullptr;
}

OBSSource ChannelManager::createClipSource(const QString &path)
{
	if (!state_.configured) {
		return nullptr;
	}
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_string(settings, "file", QFileInfo(path).absoluteFilePath().toUtf8().constData());
	const std::string name = uniqueSourceName(QFileInfo(path).completeBaseName().toStdString());
	OBSSourceAutoRelease source = obs_source_create(kClipSourceId, name.c_str(), settings, nullptr);
	if (!source) {
		return nullptr;
	}
	addToLibrary(source);
	return source.Get();
}

std::string ChannelManager::resolveSourceRef(const std::string &ref, bool create)
{
	if (ref.rfind("file:", 0) == 0) {
		const QString path = QString::fromStdString(ref.substr(5));
		OBSSource source = clipSourceFor(path);
		if (!source && create && QFileInfo::exists(path)) {
			source = createClipSource(path);
		}
		return source ? obs_source_get_uuid(source) : std::string();
	}
	OBSSourceAutoRelease source = ref.empty() ? nullptr : obs_get_source_by_uuid(ref.c_str());
	return source ? ref : std::string();
}

bool ChannelManager::sourceRefAvailable(const std::string &ref) const
{
	if (ref.rfind("file:", 0) == 0) {
		return QFileInfo::exists(QString::fromStdString(ref.substr(5)));
	}
	OBSSourceAutoRelease source = ref.empty() ? nullptr : obs_get_source_by_uuid(ref.c_str());
	return source != nullptr;
}

ChannelManager::LibraryRemoval ChannelManager::checkRemoval(const std::string &uuid) const
{
	LibraryRemoval removal;
	for (int ch = 1; ch <= (int)state_.channels.size(); ++ch) {
		if (state_.channels[(size_t)ch - 1].sourceUuid == uuid) {
			removal.loadedIn.push_back(ch);
		}
	}
	OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
	if (!source || isScene(source)) {
		return removal; // the frontend keeps scenes alive
	}

	// Used in any scene or group besides the library? Otherwise removing
	// its library item drops the last reference and OBS deletes it.
	UseSearch search{source};
	obs_enum_scenes(
		[](void *param, obs_source_t *scene) {
			auto *s = static_cast<UseSearch *>(param);
			if (strcmp(obs_source_get_name(scene), kLibrarySceneName) != 0) {
				obs_scene_t *items = obs_scene_from_source(scene);
				obs_scene_enum_items(items ? items : obs_group_from_source(scene), findInScene, s);
			}
			return !s->used;
		},
		&search);
	if (!search.used) {
		obs_enum_sources(
			[](void *param, obs_source_t *group) {
				auto *s = static_cast<UseSearch *>(param);
				if (obs_source_is_group(group)) {
					obs_scene_enum_items(obs_group_from_source(group), findInScene, s);
				}
				return !s->used;
			},
			&search);
	}
	removal.deletesSource = !search.used;
	return removal;
}

bool ChannelManager::removeFromLibrary(const std::string &uuid)
{
	if (!checkRemoval(uuid).loadedIn.empty()) {
		return false;
	}
	pm::removeFromLibrary(state_, uuid);
	OBSSourceAutoRelease library = sceneSource(kLibrarySceneName);
	if (library) {
		for (obs_sceneitem_t *item : sceneItems(obs_scene_from_source(library))) {
			if (uuidOf(obs_sceneitem_get_source(item)) == uuid) {
				obs_sceneitem_remove(item);
			}
		}
	}
	edited();
	emit structureChanged();
	return true;
}

bool ChannelManager::renameSource(const std::string &uuid, const std::string &name, QString *error)
{
	OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
	if (!source || name.empty()) {
		return false;
	}
	if (name == obs_source_get_name(source)) {
		return true;
	}
	OBSSourceAutoRelease existing = obs_get_source_by_name(name.c_str());
	if (existing) {
		*error = QString("A source named \"%1\" already exists.").arg(QString::fromStdString(name));
		return false;
	}
	obs_source_set_name(source, name.c_str());
	return true;
}

void ChannelManager::openSourceProperties(const std::string &uuid)
{
	OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
	if (source) {
		obs_frontend_open_source_properties(source);
	}
}

void ChannelManager::openSourceFiltersByUuid(const std::string &uuid)
{
	OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
	if (source) {
		obs_frontend_open_source_filters(source);
	}
}

std::vector<int> ChannelManager::channelsWithSource(const std::string &uuid) const
{
	return pm::channelsWithSource(state_, uuid);
}

// --- Master ------------------------------------------------------------------

std::vector<MasterFilter> ChannelManager::masterFilters() const
{
	std::vector<MasterFilter> result;
	OBSSourceAutoRelease mix = mixSource();
	if (!mix) {
		return result;
	}
	obs_source_enum_filters(
		mix,
		[](obs_source_t *, obs_source_t *f, void *param) {
			const char *name = obs_source_get_name(f);
			// The master fader is its own control; the compositor is plumbing,
			// and a checkbox for it would silently turn off every shader blend.
			if (strcmp(name, kMasterFilter) == 0 ||
			    strcmp(obs_source_get_unversioned_id(f), mixer::kCompositorFilterId) == 0) {
				return;
			}
			MasterFilter m;
			m.name = name;
			m.enabled = obs_source_enabled(f);
			OBSDataAutoRelease settings = obs_source_get_settings(f);
			const char *id = obs_source_get_unversioned_id(f);
			auto use = [&](const char *key, double lo, double hi, bool integer) {
				m.key = key;
				m.minimum = lo;
				m.maximum = hi;
				m.integer = integer;
				m.value = integer ? (double)obs_data_get_int(settings, key)
						  : obs_data_get_double(settings, key);
			};
			// The one parameter worth a knob, by filter type.
			if (strcmp(id, "scroll_filter") == 0) {
				const bool vertical = strstr(name, "Vert") || strstr(name, "vert");
				use(vertical ? "speed_y" : "speed_x", -500, 500, false);
			} else if (strcmp(id, "shader_filter") == 0) {
				if (obs_data_has_user_value(settings, "threshold")) {
					use("threshold", 0, 100, false);
				} else if (obs_data_has_user_value(settings, "gridWidth")) {
					use("gridWidth", 1, 32, true);
				}
			} else if (strcmp(id, "color_filter") == 0) {
				use("hue_shift", -180, 180, false);
			} else if (strcmp(id, "sharpness_filter") == 0) {
				use("sharpness", 0, 1, false);
			}
			static_cast<std::vector<MasterFilter> *>(param)->push_back(m);
		},
		&result);
	return result;
}

void ChannelManager::setMasterFilterEnabled(const std::string &name, bool enabled)
{
	OBSSourceAutoRelease mix = mixSource();
	OBSSourceAutoRelease f = mix ? obs_source_get_filter_by_name(mix, name.c_str()) : nullptr;
	if (f) {
		obs_source_set_enabled(f, enabled);
	}
}

void ChannelManager::setMasterFilterValue(const std::string &name, double value)
{
	OBSSourceAutoRelease mix = mixSource();
	OBSSourceAutoRelease f = mix ? obs_source_get_filter_by_name(mix, name.c_str()) : nullptr;
	if (!f) {
		return;
	}
	for (const MasterFilter &m : masterFilters()) {
		if (m.name == name && !m.key.empty()) {
			updateFilter(f, m.key.c_str(), std::clamp(value, m.minimum, m.maximum), m.integer);
		}
	}
}

void ChannelManager::setMasterLevel(double level)
{
	state_.masterLevel = std::clamp(level, 0.0, 1.0);
	// Moving the master fader takes over from a blackout.
	blackout_ = false;
	masterTimer_->stop();
	OBSSourceAutoRelease mix = mixSource();
	OBSSourceAutoRelease master = mix ? obs_source_get_filter_by_name(mix, kMasterFilter) : nullptr;
	updateFilter(master, "opacity", state_.masterLevel);
	applyFadeAll();
	edited();
	emit masterChanged();
}

void ChannelManager::toggleBlackout()
{
	if (!state_.configured) {
		return;
	}
	blackout_ = !blackout_;
	animateMaster(blackout_ ? 0.0 : state_.masterLevel, state_.settings.blackoutMs);
	emit masterChanged();
}

void ChannelManager::animateMaster(double target, int ms)
{
	OBSSourceAutoRelease mix = mixSource();
	OBSSourceAutoRelease master = mix ? obs_source_get_filter_by_name(mix, kMasterFilter) : nullptr;
	masterFrom_ = settingDouble(master, "opacity", state_.masterLevel);
	masterTo_ = target;
	masterStartMs_ = QDateTime::currentMSecsSinceEpoch();
	masterDurationMs_ = ms;
	if (ms <= 0) {
		masterTimer_->stop();
		updateFilter(master, "opacity", target);
		applyFadeAll();
	} else {
		masterTimer_->start();
	}
}

// --- Snapshots ---------------------------------------------------------------

namespace {

std::string filterJson(obs_source_t *f, bool withEnabled)
{
	if (!f) {
		return {};
	}
	OBSDataAutoRelease settings = obs_source_get_settings(f);
	if (!withEnabled) {
		return obs_data_get_json(settings);
	}
	OBSDataAutoRelease wrapper = obs_data_create();
	obs_data_set_bool(wrapper, "enabled", obs_source_enabled(f));
	obs_data_set_obj(wrapper, "settings", settings);
	return obs_data_get_json(wrapper);
}

void applyFilterJson(obs_source_t *f, const std::string &json, bool withEnabled)
{
	if (!f || json.empty()) {
		return;
	}
	OBSDataAutoRelease data = obs_data_create_from_json(json.c_str());
	if (!data) {
		return;
	}
	if (!withEnabled) {
		obs_source_reset_settings(f, data);
		return;
	}
	OBSDataAutoRelease settings = obs_data_get_obj(data, "settings");
	if (settings) {
		obs_source_reset_settings(f, settings);
	}
	obs_source_set_enabled(f, obs_data_get_bool(data, "enabled"));
}

} // namespace

ChannelSnapshot ChannelManager::captureChannel(int ch) const
{
	ChannelSnapshot s;
	s.sourceUuid = state_.channels[(size_t)ch - 1].sourceUuid;
	if (obs_sceneitem_t *item = mixItem(ch)) {
		s.blendMode = blendOf(ch);
		s.visible = channelUserVisible(item);
	}
	OBSSourceAutoRelease color = filter(ch, kColorFilter);
	OBSSourceAutoRelease grid = filter(ch, kGridFilter);
	OBSSourceAutoRelease distort = filter(ch, kDistortFilter);
	OBSSourceAutoRelease key = keyFilter(ch);
	OBSSourceAutoRelease opacity = filter(ch, kOpacityFilter);
	s.colorJson = filterJson(color, false);
	s.gridJson = filterJson(grid, true);
	s.distortJson = filterJson(distort, true);
	s.keyJson = filterJson(key, true);
	s.opacity = settingDouble(opacity, "opacity", 1.0);
	return s;
}

Snapshot ChannelManager::captureAll(const std::string &name) const
{
	Snapshot snapshot;
	snapshot.name = name;
	for (int ch = 1; ch <= shownCount(); ++ch) {
		snapshot.channels.push_back(captureChannel(ch));
	}
	return snapshot;
}

void ChannelManager::saveSnapshot(const std::string &name)
{
	if (!state_.configured) {
		return;
	}
	Snapshot snapshot = captureAll(name);
	for (ChannelSnapshot &c : snapshot.channels) {
		c.hasLevels = state_.settings.snapshotsIncludeLevels;
	}
	pm::saveSnapshot(state_, std::move(snapshot));
	edited();
	emit snapshotsChanged();
}

void ChannelManager::overwriteSnapshot(int index)
{
	if (index >= 0 && index < (int)state_.snapshots.size()) {
		saveSnapshot(state_.snapshots[(size_t)index].name);
	}
}

void ChannelManager::applyFx(int ch, const ChannelSnapshot &target)
{
	OBSSourceAutoRelease color = filter(ch, kColorFilter);
	OBSSourceAutoRelease grid = filter(ch, kGridFilter);
	OBSSourceAutoRelease distort = filter(ch, kDistortFilter);
	OBSSourceAutoRelease key = keyFilter(ch);
	applyFilterJson(key, target.keyJson, true);
	applyFilterJson(color, target.colorJson, false);
	applyFilterJson(grid, target.gridJson, true);
	applyFilterJson(distort, target.distortJson, true);
}

void ChannelManager::stepSnapshot(int direction)
{
	const int count = (int)state_.snapshots.size();
	if (count == 0) {
		return;
	}
	const int from = lastSnapshot_ < 0 ? (direction > 0 ? -1 : 0) : lastSnapshot_;
	recallSnapshot(((from + direction) % count + count) % count);
}

void ChannelManager::recallSnapshot(int index)
{
	if (!state_.configured || index < 0 || index >= (int)state_.snapshots.size()) {
		return;
	}
	const tempo::Service *tempo = tempo::Service::instance();
	const int wait = tempo ? tempo->msUntilLaunch() : 0;
	if (wait <= 0) {
		if (launchTimer_) {
			launchTimer_->stop();
		}
		recallSnapshotNow(index);
		return;
	}
	if (!launchTimer_) {
		launchTimer_ = new QTimer(this);
		launchTimer_->setSingleShot(true);
		launchTimer_->setTimerType(Qt::PreciseTimer);
		connect(launchTimer_, &QTimer::timeout, this, [this] {
			if (pendingSnapshot_ >= 0 && pendingSnapshot_ < (int)state_.snapshots.size()) {
				recallSnapshotNow(pendingSnapshot_);
			}
			pendingSnapshot_ = -1;
		});
	}
	// Stepping counts from the waiting snapshot.
	lastSnapshot_ = index;
	pendingSnapshot_ = index;
	launchTimer_->start(wait);
}

void ChannelManager::recallSnapshotNow(int index)
{
	if (!state_.configured || index < 0 || index >= (int)state_.snapshots.size()) {
		return;
	}
	lastSnapshot_ = index;
	const Snapshot target = state_.snapshots[(size_t)index];
	const auto plan = snapshotRecallPlan(captureAll("live"), target, [](const std::string &uuid) {
		OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
		return source != nullptr;
	});
	for (const ChannelRecall &r : plan) {
		if (r.changeSource) {
			assign(r.channel, r.target.sourceUuid); // crossfades where set
		}
		if (r.changeFx) {
			applyFx(r.channel, r.target);
		}
		if (r.changeBlend) {
			setBlend(r.channel, r.target.blendMode);
		}
		if (r.changeLevels) {
			setOpacity(r.channel, r.target.opacity);
			setVisible(r.channel, r.target.visible);
		}
	}
	blog(LOG_INFO, "[vj-mixer] recalled snapshot \"%s\" (%zu channel(s) changed)", target.name.c_str(),
	     plan.size());
	emit controlsChanged();
}

void ChannelManager::renameSnapshot(int index, const std::string &name)
{
	if (index >= 0 && index < (int)state_.snapshots.size() && !name.empty()) {
		state_.snapshots[(size_t)index].name = name;
		edited();
		emit snapshotsChanged();
	}
}

void ChannelManager::deleteSnapshot(int index)
{
	if (index >= 0 && index < (int)state_.snapshots.size()) {
		state_.snapshots.erase(state_.snapshots.begin() + index);
		edited();
		emit snapshotsChanged();
	}
}

} // namespace pm
