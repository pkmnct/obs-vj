#include "plugin/mixer/compositor-filter.hpp"

#include "core/blend.hpp"
#include "plugin/module-paths.hpp"

#include <graphics/matrix4.h>
#include <obs-module.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pm::mixer {

namespace {

// OBS's own item blend modes (obs-scene.c keeps this table private), so
// the channels that do not use a shader mode composite exactly as before.
struct FixedBlend {
	gs_blend_type srcColor, srcAlpha, dstColor, dstAlpha;
	gs_blend_op_type op;
};

FixedBlend fixedBlend(obs_blending_type type)
{
	switch (type) {
	case OBS_BLEND_ADDITIVE:
		return {GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_OP_ADD};
	case OBS_BLEND_SUBTRACT:
		return {GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_OP_REVERSE_SUBTRACT};
	case OBS_BLEND_SCREEN:
		return {GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_INVSRCCOLOR, GS_BLEND_INVSRCALPHA, GS_BLEND_OP_ADD};
	case OBS_BLEND_MULTIPLY:
		return {GS_BLEND_DSTCOLOR, GS_BLEND_DSTALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_INVSRCALPHA,
			GS_BLEND_OP_ADD};
	case OBS_BLEND_LIGHTEN:
		return {GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_OP_MAX};
	case OBS_BLEND_DARKEN:
		return {GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_OP_MIN};
	case OBS_BLEND_NORMAL:
	default:
		return {GS_BLEND_ONE, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_OP_ADD};
	}
}

struct Layer {
	obs_source_t *source = nullptr; // referenced
	matrix4 transform{};
	int shaderMode = 0; // 0: fixed-function
	obs_blending_type fixed = OBS_BLEND_NORMAL;
};

struct Compositor {
	obs_source_t *self = nullptr;
	gs_effect_t *effect = nullptr;
	gs_eparam_t *backdropParam = nullptr, *layerParam = nullptr, *imageParam = nullptr, *modeParam = nullptr,
		    *thresholdParam = nullptr, *softnessParam = nullptr, *gammaParam = nullptr;

	// Settings (read on the graphics thread under `lock`).
	std::mutex lock;
	std::unordered_map<std::string, int> modes; // channel scene name -> shader mode id
	float threshold = 0.5f, softness = 0.1f;
	bool gamma = true;
	std::atomic<bool> hasModes{false};
	int warned = 0; // fallback causes already logged (graphics thread)

	gs_texrender_t *accum[2] = {nullptr, nullptr};
	gs_texrender_t *layerTex = nullptr;
	gs_texrender_t *placed = nullptr;
	gs_color_format format = GS_RGBA;
};

void destroyTargets(Compositor *c)
{
	gs_texrender_destroy(c->accum[0]);
	gs_texrender_destroy(c->accum[1]);
	gs_texrender_destroy(c->layerTex);
	gs_texrender_destroy(c->placed);
	c->accum[0] = c->accum[1] = c->layerTex = c->placed = nullptr;
}

void update(void *data, obs_data_t *settings)
{
	auto *c = static_cast<Compositor *>(data);
	std::unordered_map<std::string, int> modes;
	obs_data_t *blends = obs_data_get_obj(settings, "blends");
	if (blends) {
		for (obs_data_item_t *item = obs_data_first(blends); item; obs_data_item_next(&item)) {
			const char *name = obs_data_item_get_name(item);
			const char *key = obs_data_item_get_string(item);
			const blend::Info *info = key ? blend::find(key) : nullptr;
			if (name && info && info->shaderMode != 0) {
				modes[name] = info->shaderMode;
			}
		}
		obs_data_release(blends);
	}
	std::lock_guard guard(c->lock);
	c->hasModes = !modes.empty();
	c->modes = std::move(modes);
	c->threshold = (float)obs_data_get_double(settings, "key_threshold");
	c->softness = (float)obs_data_get_double(settings, "key_softness");
	c->gamma = obs_data_get_bool(settings, "gamma");
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	auto *c = new Compositor;
	c->self = source;
	const QByteArray path = moduleDataPath("effects/blend.effect").toUtf8();
	if (!path.isEmpty()) {
		obs_enter_graphics();
		char *errors = nullptr;
		c->effect = gs_effect_create_from_file(path.constData(), &errors);
		if (!c->effect) {
			blog(LOG_ERROR, "[obs-vj] blend effect failed: %s", errors ? errors : "?");
		} else {
			c->backdropParam = gs_effect_get_param_by_name(c->effect, "backdrop");
			c->layerParam = gs_effect_get_param_by_name(c->effect, "layer");
			c->imageParam = gs_effect_get_param_by_name(c->effect, "image");
			c->modeParam = gs_effect_get_param_by_name(c->effect, "mode");
			c->thresholdParam = gs_effect_get_param_by_name(c->effect, "key_threshold");
			c->softnessParam = gs_effect_get_param_by_name(c->effect, "key_softness");
			c->gammaParam = gs_effect_get_param_by_name(c->effect, "use_gamma");
		}
		bfree(errors);
		obs_leave_graphics();
	}
	update(c, settings);
	return c;
}

void destroy(void *data)
{
	auto *c = static_cast<Compositor *>(data);
	obs_enter_graphics();
	destroyTargets(c);
	if (c->effect) {
		gs_effect_destroy(c->effect);
	}
	obs_leave_graphics();
	delete c;
}

struct Collect {
	Compositor *c;
	std::vector<Layer> *layers;
	std::unordered_map<std::string, int> modes;
	bool anyShader = false;
	bool unsupported = false; // an item uses something only OBS's own scene render does
};

bool collectItem(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	auto *col = static_cast<Collect *>(param);
	if (!obs_sceneitem_visible(item)) {
		return true;
	}
	obs_source_t *source = obs_sceneitem_get_source(item);
	if (!source) {
		return true;
	}
	// Crop, scale filters, the sRGB-off method and show/hide transitions are
	// applied by OBS's scene render only: leave those scenes to it.
	obs_sceneitem_crop crop{};
	obs_sceneitem_get_crop(item, &crop);
	if (crop.left || crop.right || crop.top || crop.bottom || obs_sceneitem_get_bounds_crop(item) ||
	    obs_sceneitem_get_scale_filter(item) != OBS_SCALE_DISABLE ||
	    obs_sceneitem_get_blending_method(item) != OBS_BLEND_METHOD_DEFAULT ||
	    obs_sceneitem_get_transition(item, true) || obs_sceneitem_get_transition(item, false)) {
		col->unsupported = true;
	}
	Layer layer;
	const auto it = col->modes.find(obs_source_get_name(source));
	// A mode set on the item itself (OBS's menu, obs-websocket) wins over a
	// stored shader mode.
	if (it != col->modes.end() && obs_sceneitem_get_blending_mode(item) == OBS_BLEND_NORMAL) {
		layer.shaderMode = it->second;
		col->anyShader = true;
	} else {
		layer.fixed = obs_sceneitem_get_blending_mode(item);
	}
	obs_sceneitem_force_update_transform(item);
	obs_sceneitem_get_draw_transform(item, &layer.transform);
	layer.source = obs_source_get_ref(source);
	col->layers->push_back(layer);
	return true;
}

bool isIdentity(const matrix4 &m)
{
	matrix4 id;
	matrix4_identity(&id);
	const float *a = &m.x.x, *b = &id.x.x;
	for (int i = 0; i < 16; ++i) {
		if (std::abs(a[i] - b[i]) > 1e-4f) {
			return false;
		}
	}
	return true;
}

// Framebuffer sRGB on for our own draws (sampled textures are read through
// their sRGB views), restored afterwards.
struct SrgbDraw {
	bool previous = gs_framebuffer_srgb_enabled();
	SrgbDraw() { gs_enable_framebuffer_srgb(true); }
	~SrgbDraw() { gs_enable_framebuffer_srgb(previous); }
};

void clearTarget()
{
	vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
}

// Draws `tex` (premultiplied, in `cx` x `cy` canvas pixels) through the
// "Draw" technique with the current blend state, under `transform`.
void drawTexture(Compositor *c, gs_texture_t *tex, uint32_t w, uint32_t h, const matrix4 *transform)
{
	SrgbDraw srgb;
	gs_effect_set_texture_srgb(c->imageParam, tex);
	if (transform) {
		gs_matrix_push();
		gs_matrix_mul(transform);
	}
	while (gs_effect_loop(c->effect, "Draw")) {
		gs_draw_sprite(tex, 0, w, h);
	}
	if (transform) {
		gs_matrix_pop();
	}
}

bool beginTarget(gs_texrender_t *t, uint32_t cx, uint32_t cy, gs_color_space space)
{
	gs_texrender_reset(t);
	if (!gs_texrender_begin_with_color_space(t, cx, cy, space)) {
		return false;
	}
	gs_ortho(0.0f, (float)cx, 0.0f, (float)cy, -100.0f, 100.0f);
	return true;
}

// Shader blends silently show as Normal when OBS renders the scene itself;
// say why, once per cause for the life of the filter (never re-armed, so
// passes that disagree cannot make it log every frame).
void warnOnce(Compositor *c, int cause, const char *why)
{
	if (!(c->warned & cause)) {
		c->warned |= cause;
		blog(LOG_WARNING, "[obs-vj] VJ Compositor: shader blend modes show as Normal while %s", why);
	}
}

void render(void *data, gs_effect_t *)
{
	auto *c = static_cast<Compositor *>(data);
	obs_source_t *parent = obs_filter_get_parent(c->self);
	obs_scene_t *scene = parent ? obs_scene_from_source(parent) : nullptr;
	const gs_color_space space = gs_get_color_space();
	// HDR canvases and non-linear passes keep OBS's own rendering.
	if (!c->hasModes) {
		obs_source_skip_video_filter(c->self);
		return;
	}
	if (!c->effect || !scene) {
		warnOnce(c, 4, "the blend effect did not load or this filter is not on a scene");
		obs_source_skip_video_filter(c->self);
		return;
	}
	if (!gs_get_linear_srgb() || (space != GS_CS_SRGB && space != GS_CS_SRGB_16F)) {
		warnOnce(c, 1, "the canvas is HDR or the pass is not linear");
		obs_source_skip_video_filter(c->self);
		return;
	}

	std::vector<Layer> layers;
	Collect col{c, &layers, {}, false, false};
	float threshold, softness;
	bool useGamma;
	{
		std::lock_guard guard(c->lock);
		col.modes = c->modes;
		threshold = c->threshold;
		softness = c->softness;
		useGamma = c->gamma;
	}

	if (!col.modes.empty()) {
		obs_scene_enum_items(scene, collectItem, &col);
	}
	const uint32_t cx = obs_source_get_width(parent), cy = obs_source_get_height(parent);
	if (col.anyShader && col.unsupported) {
		warnOnce(c, 2, "a channel item has a crop, scale filter, transition or sRGB-off blend method");
	}
	if (!col.anyShader || col.unsupported || !cx || !cy) {
		for (Layer &l : layers) {
			obs_source_release(l.source);
		}
		obs_source_skip_video_filter(c->self);
		return;
	}

	const gs_color_format format = gs_get_format_from_space(space);
	if (!c->accum[0] || c->format != format) {
		destroyTargets(c);
		c->format = format;
		c->accum[0] = gs_texrender_create(format, GS_ZS_NONE);
		c->accum[1] = gs_texrender_create(format, GS_ZS_NONE);
		c->layerTex = gs_texrender_create(format, GS_ZS_NONE);
		c->placed = gs_texrender_create(format, GS_ZS_NONE);
	}

	// OBS leaves framebuffer sRGB off while it renders scenes and switches it
	// on only around its own draws, so sources render the way they do natively.
	// Forcing it on here made sources that write raw encoded values (filters
	// that are not sRGB-aware) get encoded twice. We switch it on only for
	// our own passes (see SrgbDraw).
	gs_blend_state_push();

	int cur = 0;
	bool ok = beginTarget(c->accum[cur], cx, cy, space);
	if (ok) {
		clearTarget();
		gs_texrender_end(c->accum[cur]);
	}

	if (!ok) {
		gs_blend_state_pop();
		for (Layer &l : layers) {
			obs_source_release(l.source);
		}
		obs_source_skip_video_filter(c->self);
		return;
	}

	bool failed = false; // a layer could not be drawn: do not show a mix with a hole in it
	for (const Layer &layer : layers) {
		const uint32_t sw = obs_source_get_width(layer.source), sh = obs_source_get_height(layer.source);
		if (!sw || !sh) {
			continue;
		}

		// The channel as OBS would render it into a scene item texture.
		if (!beginTarget(c->layerTex, sw, sh, space)) {
			failed = true;
			continue;
		}
		clearTarget();
		gs_reset_blend_state();
		obs_source_video_render(layer.source);
		gs_texrender_end(c->layerTex);
		gs_texture_t *layerTexture = gs_texrender_get_texture(c->layerTex);

		if (layer.shaderMode == 0) {
			if (!beginTarget(c->accum[cur], cx, cy, space)) {
				failed = true;
				continue;
			}
			const FixedBlend f = fixedBlend(layer.fixed);
			gs_blend_function_separate(f.srcColor, f.dstColor, f.srcAlpha, f.dstAlpha);
			gs_blend_op(f.op);
			drawTexture(c, layerTexture, sw, sh, &layer.transform);
			gs_texrender_end(c->accum[cur]);
			continue;
		}

		// A shader mode needs the layer in canvas pixels.
		gs_texture_t *flat = layerTexture;
		if (sw != cx || sh != cy || !isIdentity(layer.transform)) {
			if (!beginTarget(c->placed, cx, cy, space)) {
				failed = true;
				continue;
			}
			clearTarget();
			gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_ZERO, GS_BLEND_ONE, GS_BLEND_ZERO);
			gs_blend_op(GS_BLEND_OP_ADD);
			drawTexture(c, layerTexture, sw, sh, &layer.transform);
			gs_texrender_end(c->placed);
			flat = gs_texrender_get_texture(c->placed);
		}

		const int next = 1 - cur;
		if (!beginTarget(c->accum[next], cx, cy, space)) {
			failed = true;
			continue;
		}
		clearTarget();
		gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_ZERO, GS_BLEND_ONE, GS_BLEND_ZERO);
		gs_blend_op(GS_BLEND_OP_ADD);
		SrgbDraw srgb;
		gs_effect_set_texture_srgb(c->backdropParam, gs_texrender_get_texture(c->accum[cur]));
		gs_effect_set_texture_srgb(c->layerParam, flat);
		gs_effect_set_int(c->modeParam, layer.shaderMode);
		gs_effect_set_float(c->thresholdParam, threshold);
		gs_effect_set_float(c->softnessParam, softness);
		gs_effect_set_bool(c->gammaParam, useGamma);
		while (gs_effect_loop(c->effect, "Blend")) {
			gs_draw_sprite(flat, 0, cx, cy);
		}
		gs_texrender_end(c->accum[next]);
		cur = next;
	}

	gs_blend_op(GS_BLEND_OP_ADD);
	gs_blend_state_pop();

	if (failed) {
		warnOnce(c, 8, "a channel could not be drawn (render target unavailable)");
		for (Layer &l : layers) {
			obs_source_release(l.source);
		}
		obs_source_skip_video_filter(c->self);
		return;
	}

	// The finished mix goes where the scene would have drawn: premultiplied
	// over whatever is below.
	gs_blend_state_push();
	gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	if (gs_texture_t *result = gs_texrender_get_texture(c->accum[cur])) {
		drawTexture(c, result, cx, cy, nullptr);
	}
	gs_blend_state_pop();

	for (Layer &l : layers) {
		obs_source_release(l.source);
	}
}

const char *name(void *)
{
	return "VJ Compositor";
}

void defaults(obs_data_t *settings)
{
	obs_data_set_default_double(settings, "key_threshold", 0.5);
	obs_data_set_default_double(settings, "key_softness", 0.1);
	obs_data_set_default_bool(settings, "gamma", true);
}

obs_properties_t *properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_float_slider(props, "key_threshold", "Luma key threshold", 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(props, "key_softness", "Luma key softness", 0.0, 1.0, 0.01);
	obs_properties_add_bool(props, "gamma", "Blend in gamma space (as Photoshop and Resolume do)");
	return props;
}

} // namespace

std::string compositorBlend(obs_source_t *filter, const char *channel)
{
	if (!filter || !channel) {
		return {};
	}
	obs_data_t *settings = obs_source_get_settings(filter);
	obs_data_t *blends = obs_data_get_obj(settings, "blends");
	std::string key = blends ? obs_data_get_string(blends, channel) : "";
	obs_data_release(blends);
	obs_data_release(settings);
	return key;
}

void setCompositorBlend(obs_source_t *filter, const char *channel, const char *key)
{
	if (!filter || !channel) {
		return;
	}
	obs_data_t *live = obs_source_get_settings(filter);
	// reset_settings clears the live object before applying, so work on a copy.
	obs_data_t *settings = obs_data_create();
	obs_data_apply(settings, live);
	obs_data_release(live);
	obs_data_t *blends = obs_data_create();
	if (obs_data_t *old = obs_data_get_obj(settings, "blends")) {
		obs_data_apply(blends, old);
		obs_data_release(old);
	}
	if (key && *key) {
		obs_data_set_string(blends, channel, key);
	} else {
		obs_data_unset_user_value(blends, channel);
	}
	// A reset, not an update: updates merge objects, so a cleared key
	// would come back.
	obs_data_set_obj(settings, "blends", blends);
	obs_source_reset_settings(filter, settings);
	obs_data_release(blends);
	obs_data_release(settings);
}

void registerCompositorFilter()
{
	obs_source_info info = {};
	info.id = kCompositorFilterId;
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB;
	info.get_name = name;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.get_defaults = defaults;
	info.get_properties = properties;
	info.video_render = render;
	obs_register_source(&info);
}

} // namespace pm::mixer
