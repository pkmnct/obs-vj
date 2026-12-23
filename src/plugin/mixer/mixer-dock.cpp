#include "plugin/mixer/mixer-dock.hpp"
#include "core/blend.hpp"
#include "plugin/flow-layout.hpp"
#include "plugin/mixer/channel-manager.hpp"
#include "plugin/mixer/clip-library.hpp"
#include "plugin/mixer/preview-atlas.hpp"
#include "plugin/midi/midi-dialog.hpp"
#include "plugin/midi/midi-router.hpp"

#include <obs-frontend-api.h>

#include <cstring>

#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDesktopServices>
#include <QContextMenuEvent>
#include <QDial>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QDrag>
#include <QDropEvent>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <functional>
#include <optional>

namespace pm {

namespace {

constexpr const char *kSourceMime = "application/x-vj-mixer-source";
constexpr const char *kClipMime = "application/x-vj-mixer-clip"; // a clip file's path
constexpr int kSectionIndent = 12;
const QColor kSelectedColor(33, 150, 243);
const QColor kPendingColor(255, 160, 0);
constexpr int kLanePreviewWidth = 320; // atlas box; drawn smaller in the lane
constexpr QSize kTileBox(160, 120);
constexpr int kLaneWidth = 200;

// OBS stores colours as 0xBBGGRR.
QColor colorFromObs(uint32_t c)
{
	return QColor(c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF);
}

uint32_t colorToObs(const QColor &c)
{
	return (uint32_t)c.red() | ((uint32_t)c.green() << 8) | ((uint32_t)c.blue() << 16);
}

// Pills in a tile's top corners: loaded channels (blue) and a load waiting
// for its beat (amber) on the right, `left` (e.g. a clip's tempo) on the
// left.
void paintBadges(QPainter &p, const QRect &rect, const QString &loaded, const QString &pending, const QString &left,
		 const QColor &leftColor)
{
	const QFontMetrics fm = p.fontMetrics();
	int right = rect.right() - 2;
	for (const auto &[text, color] : {std::pair{loaded, kSelectedColor}, std::pair{pending, kPendingColor}}) {
		if (text.isEmpty()) {
			continue;
		}
		const int w = fm.horizontalAdvance(text) + 8;
		const QRect badge(right - w + 1, rect.top() + 2, w, fm.height() + 2);
		p.fillRect(badge, color);
		p.setPen(Qt::white);
		p.drawText(badge, Qt::AlignCenter, text);
		right -= w + 2;
	}
	if (!left.isEmpty()) {
		const int w = std::min(fm.horizontalAdvance(left) + 8, std::max(0, right - rect.left() - 4));
		const QRect badge(rect.left() + 2, rect.top() + 2, w, fm.height() + 2);
		p.fillRect(badge, leftColor);
		p.setPen(Qt::white);
		p.drawText(badge, Qt::AlignCenter, fm.elidedText(left, Qt::ElideRight, w - 4));
	}
}

QIcon swatchIcon(const QColor &color)
{
	QPixmap pixmap(16, 16);
	pixmap.fill(color);
	QPainter p(&pixmap);
	p.setPen(QColor(0, 0, 0, 140));
	p.drawRect(pixmap.rect().adjusted(0, 0, -1, -1));
	return QIcon(pixmap);
}

} // namespace

// --- Preview ---------------------------------------------------------------

// Paints one box of the dock's atlas frame. While "showing", it holds
// obs_source_inc_showing on its source so captures that idle when off air
// (window capture, dshow devices set to deactivate) keep producing frames.
class PreviewView : public QWidget {
public:
	PreviewView(MixerDock *dock, QWidget *parent = nullptr) : QWidget(parent), dock_(dock)
	{
		setAttribute(Qt::WA_OpaquePaintEvent);
	}

	~PreviewView() override { setShowing(false); }

	void setSource(obs_source_t *source)
	{
		setShowing(false);
		obs_weak_source_t *weak = source ? obs_source_get_weak_source(source) : nullptr;
		weak_ = weak;
		obs_weak_source_release(weak);
	}

	const OBSWeakSource &source() const { return weak_; }

	// The colour drawn at a point, averaged over a few pixels; none outside
	// the picture.
	std::optional<QColor> colorAt(const QPoint &pos) const
	{
		const QImage &frame = dock_->frame();
		const QRect target = targetRect();
		OBSSourceAutoRelease source = obs_weak_source_get_source(weak_);
		if (!source || target.isEmpty() || !frame.rect().contains(rect_) || !target.contains(pos) ||
		    dock_->atlasFrame() < readyFrame_) {
			return std::nullopt;
		}
		const QPoint at(rect_.left() + (pos.x() - target.left()) * rect_.width() / target.width(),
				rect_.top() + (pos.y() - target.top()) * rect_.height() / target.height());
		// The atlas draws the source aspect-correct in its box, as below;
		// the bars around it are not the source.
		const uint32_t cx = obs_source_get_width(source), cy = obs_source_get_height(source);
		if (!cx || !cy) {
			return std::nullopt;
		}
		const double scale = std::min((double)rect_.width() / cx, (double)rect_.height() / cy);
		const int w = std::max(1, (int)(cx * scale)), h = std::max(1, (int)(cy * scale));
		const QRect picture(rect_.left() + (rect_.width() - w) / 2, rect_.top() + (rect_.height() - h) / 2, w, h);
		if (!picture.contains(at)) {
			return std::nullopt;
		}
		int r = 0, g = 0, b = 0, n = 0;
		for (int dy = -1; dy <= 1; ++dy) {
			for (int dx = -1; dx <= 1; ++dx) {
				const QPoint p = at + QPoint(dx, dy);
				if (picture.contains(p)) {
					const QColor c = frame.pixelColor(p);
					r += c.red();
					g += c.green();
					b += c.blue();
					++n;
				}
			}
		}
		return n ? std::optional(QColor(r / n, g / n, b / n)) : std::nullopt;
	}
	// Frames already read back hold the old layout, so a box that moved or
	// now holds another source draws from `readyFrame` on.
	void setAtlasRect(const QRect &rect, uint64_t readyFrame = 0)
	{
		if (rect != rect_ || weak_.Get() != rectSource_.Get()) {
			readyFrame_ = readyFrame;
		}
		rect_ = rect;
		rectSource_ = weak_;
	}
	void setCaption(const QString &caption)
	{
		caption_ = caption;
		update();
	}

	void setBadge(const QString &badge, const QString &pending = {})
	{
		if (badge != badge_ || pending != pending_) {
			badge_ = badge;
			pending_ = pending;
			update();
		}
	}
	void setEmptyText(const QString &text) { empty_ = text; }

	void setShowing(bool want)
	{
		if (want == showing_) {
			return;
		}
		OBSSourceAutoRelease strong = obs_weak_source_get_source(weak_);
		if (strong) {
			if (want) {
				obs_source_inc_showing(strong);
			} else {
				obs_source_dec_showing(strong);
			}
		}
		// A source destroyed while shown needs no decrement.
		showing_ = want && strong;
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.fillRect(rect(), Qt::black);
		const QImage empty;
		const QImage &frame = dock_ ? dock_->frame() : empty;
		if (weak_ && !rect_.isEmpty() && frame.rect().contains(rect_) && dock_->atlasFrame() >= readyFrame_) {
			p.setRenderHint(QPainter::SmoothPixmapTransform);
			p.drawImage(targetRect(), frame, rect_);
		} else if (!empty_.isEmpty()) {
			p.setPen(palette().color(QPalette::Disabled, QPalette::Text));
			p.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, empty_);
		}
		if (!caption_.isEmpty()) {
			QRect band(0, height() - 18, width(), 18);
			p.fillRect(band, QColor(0, 0, 0, 160));
			p.setPen(Qt::white);
			p.drawText(band.adjusted(4, 0, -4, 0), Qt::AlignVCenter | Qt::AlignLeft,
				   p.fontMetrics().elidedText(caption_, Qt::ElideRight, width() - 8));
		}
		paintBadges(p, rect(), badge_, pending_, {}, {});
		paintExtra(p);
	}

	virtual void paintExtra(QPainter &) {}

	// The library dock can outlive the mixer dock (OBS deletes docks in its
	// own order), so tiles must not assume the dock is there.
	QPointer<MixerDock> dock_;

private:
	// Where the box is drawn: its aspect kept when drawn smaller.
	QRect targetRect() const
	{
		if (rect_.isEmpty()) {
			return {};
		}
		const QSize size = rect_.size().scaled(this->size(), Qt::KeepAspectRatio);
		return QRect(QPoint((width() - size.width()) / 2, (height() - size.height()) / 2), size);
	}

	OBSWeakSource weak_;
	QRect rect_;
	OBSWeakSource rectSource_; // held, so a new source never shares its address
	uint64_t readyFrame_ = 0;
	QString caption_;
	QString badge_;
	QString pending_;
	QString empty_;
	bool showing_ = false;
};

// --- Library tile ------------------------------------------------------------

class LibraryTile : public PreviewView {
public:
	LibraryTile(MixerDock *dock, obs_source_t *source, QWidget *parent = nullptr)
		: PreviewView(dock, parent),
		  uuid_(obs_source_get_uuid(source)),
		  name_(QString::fromUtf8(obs_source_get_name(source)))
	{
		setSource(source);
		setCaption(name_);
		setFixedSize(kTileBox);
		setToolTip(name_ + "\nDrag onto a lane, or double-click to load into the selected lane (on the Tempo "
				   "dock's launch quantize)");
		setCursor(Qt::OpenHandCursor);
	}

	const std::string &uuid() const { return uuid_; }
	const QString &name() const { return name_; }
	// Matches the filter and every section above it is open: previewed.
	bool listed() const { return listed_; }
	void setListed(bool listed) { listed_ = listed; }

protected:
	void mousePressEvent(QMouseEvent *event) override
	{
		if (dock_) {
			dock_->selectLibrarySource(uuid_);
		}
		if (event->button() == Qt::LeftButton) {
			pressPos_ = event->position().toPoint();
		}
	}

	void contextMenuEvent(QContextMenuEvent *event) override
	{
		if (!dock_) {
			return;
		}
		dock_->selectLibrarySource(uuid_);
		dock_->showLibraryMenu(uuid_, event->globalPos());
	}

	void paintExtra(QPainter &p) override
	{
		if (dock_ && dock_->selectedSource() == uuid_ && dock_->selectedClip().isEmpty()) {
			p.setPen(QPen(kSelectedColor, 3));
			p.setBrush(Qt::NoBrush);
			p.drawRect(rect().adjusted(1, 1, -2, -2));
		}
	}

	void mouseMoveEvent(QMouseEvent *event) override
	{
		if (!(event->buttons() & Qt::LeftButton) ||
		    (event->position().toPoint() - pressPos_).manhattanLength() < QApplication::startDragDistance()) {
			return;
		}
		auto *mime = new QMimeData;
		mime->setData(kSourceMime, QByteArray::fromStdString(uuid_));
		mime->setText(name_);
		auto *drag = new QDrag(this);
		drag->setMimeData(mime);
		drag->setPixmap(grab().scaled(width() / 2, height() / 2));
		drag->exec(Qt::CopyAction);
	}

	void mouseDoubleClickEvent(QMouseEvent *) override
	{
		if (dock_) {
			dock_->loadIntoSelected(uuid_);
		}
	}

private:
	std::string uuid_;
	QString name_;
	QPoint pressPos_;
	bool listed_ = false;
};

// --- Clip tile ---------------------------------------------------------------

// A clip file in a clip folder: its thumbnail, name and tempo. Loading it
// makes (or reuses) a Clip source in the library.
class ClipTile : public QWidget {
public:
	ClipTile(MixerDock *dock, const ClipFile &clip, QWidget *parent = nullptr)
		: QWidget(parent),
		  dock_(dock),
		  path_(clip.path),
		  name_(clip.displayName())
	{
		setFixedSize(kTileBox);
		setCursor(Qt::OpenHandCursor);
		setAttribute(Qt::WA_OpaquePaintEvent);
	}

	const QString &path() const { return path_; }
	const QString &name() const { return name_; }
	// The library's Clip source for this file, if there is one.
	const std::string &sourceUuid() const { return sourceUuid_; }
	void setSourceUuid(const std::string &uuid) { sourceUuid_ = uuid; }

	void setThumbnail(const QImage &image)
	{
		thumbnail_ = image;
		update();
	}
	void setTempo(const QString &text, const QColor &color, const QString &tip)
	{
		if (text != tempo_ || color != tempoColor_) {
			tempo_ = text;
			tempoColor_ = color;
			update();
		}
		setToolTip(path_ + "\n" + tip +
			   "\nDrag onto a lane, or double-click to load into the selected lane (on the Tempo dock's "
			   "launch quantize)");
	}
	void setBadge(const QString &loaded, const QString &pending)
	{
		if (loaded != loaded_ || pending != pending_) {
			loaded_ = loaded;
			pending_ = pending;
			update();
		}
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.fillRect(rect(), Qt::black);
		if (!thumbnail_.isNull()) {
			const QSize size = thumbnail_.size().scaled(this->size(), Qt::KeepAspectRatio);
			p.setRenderHint(QPainter::SmoothPixmapTransform);
			p.drawImage(QRect(QPoint((width() - size.width()) / 2, (height() - size.height()) / 2), size),
				    thumbnail_);
		} else {
			p.setPen(palette().color(QPalette::Disabled, QPalette::Text));
			p.drawText(rect(), Qt::AlignCenter, QFileInfo(path_).suffix().toUpper());
		}
		const QRect band(0, height() - 18, width(), 18);
		p.fillRect(band, QColor(0, 0, 0, 160));
		p.setPen(Qt::white);
		p.drawText(band.adjusted(4, 0, -4, 0), Qt::AlignVCenter | Qt::AlignLeft,
			   p.fontMetrics().elidedText(name_, Qt::ElideRight, width() - 8));
		paintBadges(p, rect(), loaded_, pending_, tempo_, tempoColor_);
		if (dock_ && dock_->selectedClip() == path_) {
			p.setPen(QPen(kSelectedColor, 3));
			p.setBrush(Qt::NoBrush);
			p.drawRect(rect().adjusted(1, 1, -2, -2));
		}
	}

	void mousePressEvent(QMouseEvent *event) override
	{
		if (dock_) {
			dock_->selectClip(path_);
		}
		if (event->button() == Qt::LeftButton) {
			pressPos_ = event->position().toPoint();
		}
	}

	void contextMenuEvent(QContextMenuEvent *event) override
	{
		if (dock_) {
			dock_->selectClip(path_);
			dock_->showClipMenu(path_, event->globalPos());
		}
	}

	void mouseMoveEvent(QMouseEvent *event) override
	{
		if (!(event->buttons() & Qt::LeftButton) ||
		    (event->position().toPoint() - pressPos_).manhattanLength() < QApplication::startDragDistance()) {
			return;
		}
		auto *mime = new QMimeData;
		mime->setData(kClipMime, path_.toUtf8());
		mime->setText(name_);
		auto *drag = new QDrag(this);
		drag->setMimeData(mime);
		drag->setPixmap(grab().scaled(width() / 2, height() / 2));
		drag->exec(Qt::CopyAction);
	}

	void mouseDoubleClickEvent(QMouseEvent *) override
	{
		if (dock_) {
			dock_->loadClip(dock_->selectedChannel(), path_);
		}
	}

private:
	QPointer<MixerDock> dock_;
	QString path_;
	QString name_;
	std::string sourceUuid_;
	QImage thumbnail_;
	QString tempo_;
	QColor tempoColor_;
	QString loaded_;
	QString pending_;
	QPoint pressPos_;
};

// --- Library section -----------------------------------------------------------

// A collapsible group of library tiles, with nested groups below its own
// tiles: the source types, clip folders and their subfolders.
class LibrarySection : public QWidget {
public:
	LibrarySection(MixerDock *dock, const QString &key, const QString &title, int depth, QWidget *parent = nullptr)
		: QWidget(parent),
		  key(key),
		  title(title),
		  depth(depth),
		  header_(new QToolButton),
		  body_(new QWidget)
	{
		auto *layout = new QVBoxLayout(this);
		layout->setContentsMargins(depth > 0 ? kSectionIndent : 0, 0, 0, 0);
		layout->setSpacing(2);
		header_->setAutoRaise(true);
		header_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
		header_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
		header_->setContextMenuPolicy(Qt::CustomContextMenu);
		QFont font = header_->font();
		font.setBold(depth == 0);
		header_->setFont(font);
		layout->addWidget(header_);
		auto *bodyLayout = new QVBoxLayout(body_);
		bodyLayout->setContentsMargins(0, 0, 0, 0);
		bodyLayout->setSpacing(2);
		hint_ = new QLabel;
		hint_->setWordWrap(true);
		hint_->setEnabled(false);
		hint_->hide();
		bodyLayout->addWidget(hint_);
		grid = new QGridLayout;
		grid->setAlignment(Qt::AlignLeft | Qt::AlignTop);
		bodyLayout->addLayout(grid);
		children_ = new QVBoxLayout;
		children_->setSpacing(2);
		bodyLayout->addLayout(children_);
		layout->addWidget(body_);
		QPointer<MixerDock> guarded(dock); // the library dock can outlive the mixer dock
		connect(header_, &QToolButton::clicked, this, [this, dock = guarded] {
			if (dock) {
				dock->toggleSection(this);
			}
		});
		connect(header_, &QToolButton::customContextMenuRequested, this, [this, dock = guarded](const QPoint &pos) {
			if (dock) {
				dock->showSectionMenu(this, header_->mapToGlobal(pos));
			}
		});
	}

	void addChild(LibrarySection *child)
	{
		children_->addWidget(child);
		children.push_back(child);
	}
	void setHint(const QString &text)
	{
		hint_->setText(text);
		hint_->setVisible(!text.isEmpty());
	}
	bool hasHint() const { return !hint_->text().isEmpty(); }
	void setHeaderTip(const QString &tip) { header_->setToolTip(tip); }

	bool expanded() const { return expanded_; }
	// `open`: expanded, or forced open while filtering.
	void showState(bool open, int count)
	{
		header_->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
		// "&&": a single "&" would be a mnemonic and vanish.
		QString text = title;
		text.replace('&', "&&");
		header_->setText(count > 0 ? QString("%1  (%2)").arg(text).arg(count) : text);
		body_->setVisible(open);
	}
	void setExpanded(bool expanded) { expanded_ = expanded; }

	const QString key;
	const QString title;
	const int depth;
	// Clip folders: the folder, and the subfolder under it ("" for the
	// folder itself). Empty for other sections.
	QString root;
	QString subfolder;
	bool alwaysShown = false; // shown even with nothing in it (Clips)
	QGridLayout *grid;
	int columns = 0;
	std::vector<QWidget *> items; // tiles, in order
	std::vector<LibrarySection *> children;

private:
	QToolButton *header_;
	QWidget *body_;
	QLabel *hint_;
	QVBoxLayout *children_;
	bool expanded_ = true;
};

// --- Library and master panels ---------------------------------------------

// The contents of the library and master docks. OBS owns each panel once it
// is a dock and may delete it before or after the MixerDock, so the dock
// reaches a panel only through one QPointer, and the panel's widgets and
// state go with it. A panel shows a hint until the collection is set up.
class VjPanel : public QStackedWidget {
public:
	explicit VjPanel(MixerDock *dock) : dock_(dock), content_(new QWidget)
	{
		auto *hint = new QLabel("Set up the VJ Mixer first (Docks > VJ Mixer).");
		hint->setWordWrap(true);
		hint->setAlignment(Qt::AlignTop | Qt::AlignLeft);
		hint->setEnabled(false);
		addWidget(hint);
		addWidget(content_);
		installEventFilter(dock);
	}

	// The page shown once the collection is set up; the dock fills it.
	QWidget *content() const { return content_; }

protected:
	QPointer<MixerDock> dock_;

private:
	QWidget *content_;
};

class LibraryPanel : public VjPanel {
public:
	using VjPanel::VjPanel;
	// Before the children go: the tiles are still alive, and the dock drops
	// its pointer so nothing reaches them from here on.
	~LibraryPanel() override
	{
		if (dock_) {
			dock_->libraryGone();
		}
	}

	QLineEdit *filter = nullptr;
	QCheckBox *live = nullptr;
	QMenu *addMenu = nullptr;
	QToolButton *removeButton = nullptr;
	QToolButton *propertiesButton = nullptr;
	QToolButton *filtersButton = nullptr;
	QLabel *empty = nullptr;
	QScrollArea *scroll = nullptr;
	QWidget *host = nullptr;
	QVBoxLayout *sectionsLayout = nullptr;
	std::vector<LibrarySection *> sections; // top level, by type
	std::vector<LibraryTile *> tiles;       // every source tile, in any section
	std::vector<ClipTile *> clipTiles;
	std::vector<std::string> keys; // sources and clips, to skip needless rebuilds
	QWidget *analysisBar = nullptr;
	QLabel *analysisLabel = nullptr;
	QPushButton *analysisButton = nullptr;
};

class MasterPanel : public VjPanel {
public:
	using VjPanel::VjPanel;
	~MasterPanel() override
	{
		if (dock_) {
			dock_->masterGone();
		}
	}

	QSlider *fader = nullptr;
	QPushButton *blackout = nullptr;
	QVBoxLayout *rows = nullptr;
	std::vector<std::string> names;
};

// --- Lane --------------------------------------------------------------------

constexpr const char *kPreviewTip = "Pre-fader: the channel with key, hue, grid and distort, before opacity and mute";

class MixerLane : public QFrame {
public:
	MixerLane(MixerDock *dock, ChannelManager *mixer, int channel, QWidget *parent = nullptr)
		: QFrame(parent),
		  dock_(dock),
		  mixer_(mixer),
		  channel_(channel)
	{
		setAcceptDrops(true);
		setObjectName("lane");
		setFrameShape(QFrame::StyledPanel);
		setFixedWidth(kLaneWidth);
		auto *root = new QVBoxLayout(this);
		root->setContentsMargins(6, 6, 6, 6);
		root->setSpacing(4);

		auto *header = new QHBoxLayout;
		title_ = new QLabel(QString::fromStdString(channelSceneName(channel)));
		QFont bold = title_->font();
		bold.setBold(true);
		title_->setFont(bold);
		hint_ = new QLabel("mouse only");
		hint_->setEnabled(false);
		strip_ = new QComboBox;
		strip_->setToolTip("The controller strip (fader and knob) that drives this channel");
		header->addWidget(title_);
		header->addStretch();
		header->addWidget(hint_);
		header->addWidget(strip_);
		root->addLayout(header);
		connect(strip_, &QComboBox::activated, this, [this](int index) {
			MidiRouter *midi = dock_->midi();
			const int strip = strip_->itemData(index).toInt();
			// One strip per channel: unlink the one that drove it before.
			const int previous = midi->stripForChannel(channel_);
			if (previous >= 0 && previous != strip) {
				midi->linkStrip(previous, 0);
			}
			if (strip >= 0) {
				midi->linkStrip(strip, channel_);
			}
		});

		preview_ = new PreviewView(dock);
		preview_->setMinimumHeight(110);
		preview_->setEmptyText("Drop a source here");
		preview_->setToolTip(kPreviewTip);
		preview_->installEventFilter(this);
		root->addWidget(preview_);

		source_ = new QComboBox;
		source_->setToolTip("Source loaded in this channel (or drag a library tile onto the lane)");
		root->addWidget(source_);

		// Reset, and Fit / Fill / Stretch.
		auto *fitRow = new QHBoxLayout;
		reset_ = new QToolButton;
		reset_->setText("Reset");
		reset_->setAutoRaise(true);
		reset_->setToolTip("Clear the source's transform and crop and size it to the full output (how is set "
				   "in the mixer settings)");
		fitRow->addWidget(reset_);
		connect(reset_, &QToolButton::clicked, this, [this] { mixer_->resetPlacement(channel_); });
		fitGroup_ = new QButtonGroup(this);
		const std::pair<FitMode, const char *> fits[] = {
			{FitMode::Fit, "Fit"}, {FitMode::Fill, "Fill"}, {FitMode::Stretch, "Stretch"}};
		for (const auto &[mode, label] : fits) {
			auto *button = new QToolButton;
			button->setText(label);
			button->setCheckable(true);
			button->setAutoRaise(true);
			fitGroup_->addButton(button, (int)mode);
			fitRow->addWidget(button);
		}
		fitGroup_->buttons()[0]->setToolTip("Fit inside the canvas");
		fitGroup_->buttons()[1]->setToolTip("Cover the canvas, cropping the overflow");
		fitGroup_->buttons()[2]->setToolTip("Stretch to the canvas");
		fitGroup_->setExclusive(false); // "free" shows none checked
		fitRow->addStretch();
		root->addLayout(fitRow);

		// Media transport, for sources with media controls.
		transport_ = new QWidget;
		auto *transport = new QHBoxLayout(transport_);
		transport->setContentsMargins(0, 0, 0, 0);
		auto tool = [&](const char *text, const char *tip, std::function<void()> action) {
			auto *button = new QToolButton;
			button->setText(QString::fromUtf8(text));
			button->setToolTip(tip);
			button->setAutoRaise(true);
			connect(button, &QToolButton::clicked, this, action);
			transport->addWidget(button);
			return button;
		};
		playPause_ = tool("⏯", "Play / pause", [this] { mixer_->mediaPlayPause(channel_); });
		QToolButton *restart = tool("↺", "Restart", [this] { mixer_->mediaRestart(channel_); });
		QToolButton *previous = tool("⏮", "Previous", [this] { mixer_->mediaPrevious(channel_); });
		QToolButton *next = tool("⏭", "Next", [this] { mixer_->mediaNext(channel_); });
		speed_ = new QSpinBox;
		speed_->setRange(1, 200);
		speed_->setSuffix("%");
		speed_->setToolTip("Playback speed");
		transport->addWidget(speed_);
		transport->addStretch();
		root->addWidget(transport_);

		// Fader, hue dial and mute.
		auto *mixRow = new QHBoxLayout;
		opacity_ = new QSlider(Qt::Vertical);
		opacity_->setRange(0, 1000);
		opacity_->setMinimumHeight(110);
		opacity_->setToolTip(QString("Channel opacity (the Opacity filter on %1)")
					     .arg(QString::fromStdString(channelSceneName(channel))));
		mixRow->addWidget(opacity_);
		auto *dialColumn = new QVBoxLayout;
		hue_ = new QDial;
		hue_->setRange(-180, 180);
		hue_->setWrapping(true);
		hue_->setNotchesVisible(true);
		hue_->setFixedSize(64, 64);
		hue_->setToolTip("Hue shift (Color Correction on the channel)");
		hueLabel_ = new QLabel;
		hueLabel_->setAlignment(Qt::AlignCenter);
		mute_ = new QPushButton("Mute");
		mute_->setCheckable(true);
		mute_->setToolTip("Hide the channel in the mix scene");
		dialColumn->addWidget(hue_, 0, Qt::AlignHCenter);
		dialColumn->addWidget(hueLabel_);
		dialColumn->addWidget(mute_);
		dialColumn->addStretch();
		mixRow->addLayout(dialColumn);
		root->addLayout(mixRow);
		pickup_ = new QLabel;
		pickup_->setWordWrap(true);
		pickup_->setToolTip("The controller is waiting to pick up: move it to the on-screen value to take over");
		pickup_->setStyleSheet("color: #FF9800;");
		pickup_->hide();
		root->addWidget(pickup_);

		// Grid.
		auto *gridRow = new QHBoxLayout;
		grid_ = new QCheckBox("Grid");
		gridW_ = new QSpinBox;
		gridH_ = new QSpinBox;
		for (QSpinBox *spin : {gridW_, gridH_}) {
			spin->setRange(1, 32);
		}
		gridW_->setToolTip("Tiles across");
		gridH_->setToolTip("Tiles down");
		gridRow->addWidget(grid_);
		gridRow->addWidget(gridW_);
		gridRow->addWidget(new QLabel("x"));
		gridRow->addWidget(gridH_);
		root->addLayout(gridRow);

		// Distort.
		auto *distortRow = new QHBoxLayout;
		distort_ = new QCheckBox("Distort");
		distortAmount_ = new QSlider(Qt::Horizontal);
		distortAmount_->setRange(0, 100);
		distortRow->addWidget(distort_);
		distortRow->addWidget(distortAmount_);
		root->addLayout(distortRow);

		// Chroma key: on/off, the colour (presets, custom, or picked from
		// the preview) and, while on, the amounts.
		auto *keyRow = new QHBoxLayout;
		key_ = new QCheckBox("Key");
		key_->setToolTip("Chroma key the channel (the Chroma Key filter, applied before hue, grid and distort)");
		keyColor_ = new QToolButton;
		keyColor_->setAutoRaise(true);
		keyColor_->setPopupMode(QToolButton::InstantPopup);
		keyColor_->setToolTip("The colour keyed out");
		auto *colors = new QMenu(keyColor_);
		const std::pair<const char *, const char *> presets[] = {
			{"green", "Green"}, {"blue", "Blue"}, {"magenta", "Magenta"}};
		for (const auto &[type, label] : presets) {
			QAction *action = colors->addAction(label);
			action->setCheckable(true);
			action->setData(QString::fromUtf8(type));
			connect(action, &QAction::triggered, this, [this, preset = type] {
				mixer_->setKeyPreset(channel_, preset);
				mixer_->setKeyEnabled(channel_, true);
				keyColorType_ = preset;
				syncKeyChecks();
			});
		}
		colors->addSeparator();
		QAction *custom = colors->addAction("Custom colour...");
		custom->setCheckable(true);
		custom->setData(QString("custom"));
		connect(custom, &QAction::triggered, this, [this] {
			const QColor color = QColorDialog::getColor(keyColorValue_, this, "Key colour");
			if (color.isValid()) {
				mixer_->setKeyColor(channel_, colorToObs(color));
				mixer_->setKeyEnabled(channel_, true);
				keyColorType_ = "custom";
			}
			syncKeyChecks(); // Qt toggled it; a cancelled dialog changed nothing
		});
		keyColor_->setMenu(colors);
		keyPick_ = new QToolButton;
		keyPick_->setText("Pick");
		keyPick_->setCheckable(true);
		keyPick_->setAutoRaise(true);
		keyPick_->setToolTip("Pick the key colour from the preview: it shows the source unkeyed until you click "
				     "(right-click to cancel). The program is not affected.");
		keyRow->addWidget(key_);
		keyRow->addStretch();
		keyRow->addWidget(keyColor_);
		keyRow->addWidget(keyPick_);
		root->addLayout(keyRow);

		keyDetails_ = new QWidget;
		auto *keyGrid = new QGridLayout(keyDetails_);
		keyGrid->setContentsMargins(0, 0, 0, 0);
		keyGrid->setVerticalSpacing(2);
		auto keySlider = [&](int row, const char *label, const char *tip) {
			auto *name = new QLabel(label);
			auto *slider = new QSlider(Qt::Horizontal);
			slider->setRange(1, 1000);
			slider->setToolTip(tip);
			name->setToolTip(tip);
			keyGrid->addWidget(name, row, 0);
			keyGrid->addWidget(slider, row, 1);
			return slider;
		};
		keySimilarity_ = keySlider(0, "Similarity", "How close to the key colour a pixel must be to be keyed out");
		keySmoothness_ = keySlider(1, "Smooth", "How softly the edge of the key fades");
		keySpill_ = keySlider(2, "Spill", "Removes the key colour reflected onto the subject");
		keyDetails_->hide();
		root->addWidget(keyDetails_);

		auto *blendRow = new QHBoxLayout;
		blend_ = new QComboBox;
		const char *group = nullptr;
		for (const blend::Info &mode : blend::kModes) {
			if (!group || std::strcmp(group, mode.group) != 0) {
				if (group) {
					blend_->insertSeparator(blend_->count());
				}
				group = mode.group;
			}
			blend_->addItem(QString::fromUtf8(mode.label), QString::fromUtf8(mode.key));
		}
		blend_->setToolTip("Blend mode of the channel in the mix scene. Basic modes are OBS's own; the others "
				   "are drawn by the VJ Compositor and show as Normal without this plugin.");
		transition_ = new QSpinBox;
		transition_->setRange(-1, 10000);
		transition_->setSingleStep(100);
		transition_->setSuffix(" ms");
		transition_->setSpecialValueText("default");
		transition_->setToolTip("Crossfade when loading a new source (-1: the default from settings, 0: cut)");
		blendRow->addWidget(blend_, 1);
		blendRow->addWidget(transition_, 1);
		root->addLayout(blendRow);

		auto *fxRow = new QHBoxLayout;
		auto *channelFx = new QPushButton("Channel FX...");
		auto *sourceFx = new QPushButton("Source FX...");
		channelFx->setToolTip("Filters on this channel; they stay when the source changes");
		sourceFx->setToolTip("The loaded source's own filters (keys, crops); they travel with the source");
		fxRow->addWidget(channelFx);
		fxRow->addWidget(sourceFx);
		root->addLayout(fxRow);
		sourceFx_ = sourceFx;

		connect(source_, &QComboBox::activated, this, [this](int index) {
			mixer_->load(channel_, source_->itemData(index).toString().toStdString());
		});
		connect(fitGroup_, &QButtonGroup::idClicked, this,
			[this](int id) { mixer_->setFit(channel_, (FitMode)id); });
		connect(speed_, &QSpinBox::valueChanged, this, [this](int v) { mixer_->setSpeed(channel_, v); });
		connect(opacity_, &QSlider::valueChanged, this,
			[this](int v) { mixer_->setOpacity(channel_, v / 1000.0); });
		connect(hue_, &QDial::valueChanged, this, [this](int v) {
			// Dragging snaps to zero within a few degrees, so "no shift" is
			// easy to land on. Only the mouse: keys and MIDI move in steps
			// that a snap would trap at zero.
			constexpr int kSnapDegrees = 4;
			if (hue_->isSliderDown() && v != 0 && std::abs(v) <= kSnapDegrees) {
				hue_->setValue(0); // re-enters with v == 0
				return;
			}
			hueLabel_->setText(QString("%1°").arg(v));
			mixer_->setHue(channel_, v);
		});
		connect(mute_, &QPushButton::toggled, this, [this](bool muted) { mixer_->setVisible(channel_, !muted); });
		connect(grid_, &QCheckBox::toggled, this, [this](bool on) { mixer_->setGridEnabled(channel_, on); });
		auto gridSize = [this] { mixer_->setGridSize(channel_, gridW_->value(), gridH_->value()); };
		connect(gridW_, &QSpinBox::valueChanged, this, gridSize);
		connect(gridH_, &QSpinBox::valueChanged, this, gridSize);
		connect(distort_, &QCheckBox::toggled, this, [this](bool on) { mixer_->setDistortEnabled(channel_, on); });
		connect(distortAmount_, &QSlider::valueChanged, this,
			[this](int v) { mixer_->setDistortAmount(channel_, v); });
		connect(key_, &QCheckBox::toggled, this, [this](bool on) {
			mixer_->setKeyEnabled(channel_, on);
			keyDetails_->setVisible(on || picking_);
		});
		connect(keyPick_, &QToolButton::toggled, this, [this](bool on) { dock_->pickKeyColor(channel_, on); });
		connect(keySimilarity_, &QSlider::valueChanged, this,
			[this](int v) { mixer_->setKeySimilarity(channel_, v); });
		connect(keySmoothness_, &QSlider::valueChanged, this,
			[this](int v) { mixer_->setKeySmoothness(channel_, v); });
		connect(keySpill_, &QSlider::valueChanged, this, [this](int v) { mixer_->setKeySpill(channel_, v); });
		connect(blend_, &QComboBox::activated, this, [this](int index) {
			mixer_->setBlend(channel_, blend_->itemData(index).toString().toStdString());
		});
		connect(transition_, &QSpinBox::valueChanged, this, [this](int ms) { mixer_->setTransitionMs(channel_, ms); });
		connect(channelFx, &QPushButton::clicked, this, [this] { mixer_->openChannelFilters(channel_); });
		connect(sourceFx, &QPushButton::clicked, this, [this] { mixer_->openSourceFilters(channel_); });

		using midi::Param;
		auto target = [channel](Param p) { return midi::Target{p, channel}; };
		dock_->attachMidi(opacity_, {{"", target(Param::Opacity)}});
		dock_->attachMidi(hue_, {{"", target(Param::Hue)}});
		dock_->attachMidi(mute_, {{"", target(Param::Mute)}});
		dock_->attachMidi(grid_, {{"", target(Param::GridEnabled)}});
		dock_->attachMidi(gridW_, {{"", target(Param::GridWidth)}});
		dock_->attachMidi(gridH_, {{"", target(Param::GridHeight)}});
		dock_->attachMidi(distort_, {{"", target(Param::DistortEnabled)}});
		dock_->attachMidi(distortAmount_, {{"", target(Param::DistortAmount)}});
		dock_->attachMidi(key_, {{"", target(Param::KeyEnabled)}});
		dock_->attachMidi(keySimilarity_, {{"", target(Param::KeySimilarity)}});
		dock_->attachMidi(keySmoothness_, {{"", target(Param::KeySmoothness)}});
		dock_->attachMidi(keySpill_, {{"", target(Param::KeySpill)}});
		dock_->attachMidi(transition_, {{"", target(Param::TransitionMs)}});
		dock_->attachMidi(source_, {{"next source", target(Param::NextSource)},
					    {"previous source", target(Param::PreviousSource)}});
		for (QAbstractButton *b : fitGroup_->buttons()) {
			dock_->attachMidi(b, {{"", target(Param::CycleFit)}});
		}
		dock_->attachMidi(playPause_, {{"", target(Param::MediaPlayPause)}});
		dock_->attachMidi(restart, {{"", target(Param::MediaRestart)}});
		dock_->attachMidi(previous, {{"", target(Param::MediaPrevious)}});
		dock_->attachMidi(next, {{"", target(Param::MediaNext)}});
		dock_->attachMidi(title_, {{"", target(Param::SelectLane)}});
	}

	// Strip picker, hint and pickup marker.
	void refreshMidi()
	{
		MidiRouter *midi = dock_->midi();
		const int strips = midi->stripCount();
		strip_->setVisible(strips > 0);
		hint_->setVisible(strips == 0);
		if (strips > 0) {
			QSignalBlocker block(strip_);
			strip_->clear();
			strip_->addItem("no strip", -1);
			const midi::Profile &profile = midi->config().profile;
			for (int s = 0; s < strips; ++s) {
				QStringList ids;
				for (const midi::StripControl &sc : profile.strips[(size_t)s].controls) {
					ids << QString::fromStdString(sc.control);
				}
				strip_->addItem(ids.isEmpty() ? QString::fromStdString(profile.strips[(size_t)s].name)
							      : ids.join(" / "),
						s);
			}
			strip_->setCurrentIndex(std::max(0, strip_->findData(midi->stripForChannel(channel_))));
		}

		QStringList waiting;
		if (auto at = midi->pickup({midi::Param::Opacity, channel_})) {
			waiting << QString("fader at %1%").arg(std::lround(*at * 100));
		}
		if (auto at = midi->pickup({midi::Param::Hue, channel_})) {
			waiting << QString("knob at %1°").arg(std::lround(*at));
		}
		pickup_->setText(waiting.isEmpty() ? QString() : "Pick up: " + waiting.join(", "));
		pickup_->setVisible(!waiting.isEmpty());
	}

	int channel() const { return channel_; }
	PreviewView *preview() const { return preview_; }

	// The colour menu's check marks follow the filter, not the last click.
	void syncKeyChecks()
	{
		for (QAction *action : keyColor_->menu()->actions()) {
			action->setChecked(action->data().toString().toStdString() == keyColorType_);
		}
	}

	// Picking the key colour: the preview shows the loaded source unkeyed
	// and a click on it sets the colour.
	bool picking() const { return picking_; }
	void setPicking(bool picking)
	{
		picking_ = picking;
		pickedSource_ = picking ? sourceUuid_ : std::string();
		{
			QSignalBlocker block(keyPick_);
			keyPick_->setChecked(picking);
		}
		preview_->setMouseTracking(picking);
		preview_->setCursor(picking ? Qt::CrossCursor : Qt::ArrowCursor);
		if (picking) {
			preview_->setFocus(Qt::OtherFocusReason); // for Escape
			pickFrame_ = dock_->atlasFrame();
		}
		preview_->setToolTip(picking ? "Click the colour to key out (right-click to cancel)" : kPreviewTip);
		preview_->setCaption(picking ? "Click the key colour" : caption_);
		keyColor_->setIcon(swatchIcon(keyColorValue_));
		keyDetails_->setVisible(picking || key_->isChecked());
	}

	void setSelected(bool selected)
	{
		setStyleSheet(selected ? "QFrame#lane { border: 2px solid #2196F3; }" : QString());
	}

	void setSources(const std::vector<std::pair<std::string, QString>> &sources)
	{
		QSignalBlocker block(source_);
		source_->clear();
		source_->addItem("(empty)", QString());
		for (const auto &[uuid, name] : sources) {
			source_->addItem(name, QString::fromStdString(uuid));
		}
	}

	void refresh(const ChannelControls &c, const QString &shaderTip)
	{
		{
			QSignalBlocker block(source_);
			int index = source_->findData(QString::fromStdString(c.sourceUuid));
			if (index < 0 && !c.sourceUuid.empty()) {
				source_->addItem(c.sourceMissing ? "(missing source)" : c.sourceName,
						 QString::fromStdString(c.sourceUuid));
				index = source_->count() - 1;
			}
			source_->setCurrentIndex(std::max(0, index));
		}
		sourceUuid_ = c.sourceUuid;
		if (picking_ && c.sourceUuid != pickedSource_) {
			dock_->pickKeyColor(channel_, false); // a different source: the sample is stale
		}
		caption_ = c.sourceMissing ? "(missing source)" : c.sourceName;
		preview_->setCaption(picking_ ? "Click the key colour" : caption_);

		for (QAbstractButton *b : fitGroup_->buttons()) {
			b->setChecked(fitGroup_->id(b) == (int)c.fit);
			b->setEnabled(!c.sourceUuid.empty() && !c.sourceMissing);
		}
		reset_->setEnabled(!c.sourceUuid.empty() && !c.sourceMissing);

		transport_->setVisible(c.media);
		playPause_->setText(c.mediaState == OBS_MEDIA_STATE_PLAYING ? "⏸" : "▶");
		speed_->setVisible(c.hasSpeed);
		if (!speed_->hasFocus()) {
			QSignalBlocker block(speed_);
			speed_->setValue((int)c.speed);
		}

		if (!opacity_->isSliderDown()) {
			QSignalBlocker block(opacity_);
			opacity_->setValue((int)std::lround(c.opacity * 1000));
		}
		if (!hue_->isSliderDown()) {
			QSignalBlocker block(hue_);
			hue_->setValue((int)std::lround(c.hue));
		}
		hueLabel_->setText(QString("%1°").arg(hue_->value()));
		{
			QSignalBlocker block(mute_);
			mute_->setChecked(!c.visible);
			mute_->setEnabled(c.inMix);
		}

		{
			QSignalBlocker b1(grid_), b2(gridW_), b3(gridH_);
			grid_->setChecked(c.gridEnabled);
			if (!gridW_->hasFocus()) {
				gridW_->setValue(c.gridWidth);
			}
			if (!gridH_->hasFocus()) {
				gridH_->setValue(c.gridHeight);
			}
		}
		for (QWidget *w : std::initializer_list<QWidget *>{grid_, gridW_, gridH_}) {
			w->setEnabled(c.gridAvailable);
			w->setToolTip(c.gridAvailable ? QString() : shaderTip);
		}
		{
			QSignalBlocker b1(distort_), b2(distortAmount_);
			distort_->setChecked(c.distortEnabled);
			if (!distortAmount_->isSliderDown()) {
				distortAmount_->setValue((int)std::lround(c.distortAmount));
			}
		}
		for (QWidget *w : std::initializer_list<QWidget *>{distort_, distortAmount_}) {
			w->setEnabled(c.distortAvailable);
			w->setToolTip(c.distortAvailable ? QString() : shaderTip);
		}

		{
			QSignalBlocker b1(key_), b2(keySimilarity_), b3(keySmoothness_), b4(keySpill_);
			key_->setChecked(c.keyEnabled);
			const std::pair<QSlider *, int> amounts[] = {
				{keySimilarity_, c.keySimilarity}, {keySmoothness_, c.keySmoothness}, {keySpill_, c.keySpill}};
			for (const auto &[slider, value] : amounts) {
				if (!slider->isSliderDown()) {
					slider->setValue(value);
				}
			}
		}
		keyColorValue_ = colorFromObs(c.keyColor);
		if (!picking_) {
			keyColor_->setIcon(swatchIcon(keyColorValue_));
		}
		keyColorType_ = c.keyColorType;
		syncKeyChecks();
		keyDetails_->setVisible(c.keyEnabled || picking_);
		for (QWidget *w : std::initializer_list<QWidget *>{key_, keyColor_, keyDetails_}) {
			w->setEnabled(c.keyAvailable);
		}
		keyPick_->setEnabled(c.keyAvailable && !c.sourceUuid.empty() && !c.sourceMissing);

		{
			QSignalBlocker block(blend_);
			blend_->setCurrentIndex(std::max(0, blend_->findData(QString::fromStdString(c.blend))));
			blend_->setEnabled(c.inMix);
		}
		if (!transition_->hasFocus()) {
			QSignalBlocker block(transition_);
			transition_->setValue(c.transitionIsDefault ? -1 : c.transitionMs);
		}
		sourceFx_->setEnabled(!c.sourceUuid.empty() && !c.sourceMissing);
		setEnabled(c.exists);
	}

protected:
	void mousePressEvent(QMouseEvent *event) override
	{
		dock_->selectChannel(channel_);
		QFrame::mousePressEvent(event);
	}

	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (watched == preview_ && swallowRelease_ && event->type() == QEvent::MouseButtonRelease) {
			// The release of the click that ended a pick goes nowhere.
			swallowRelease_ = false;
			return true;
		}
		if (watched == preview_ && event->type() == QEvent::MouseButtonPress && !picking_) {
			swallowRelease_ = false; // the release never came; this is a fresh click
		}
		if (watched != preview_ || !picking_) {
			return QFrame::eventFilter(watched, event);
		}
		// Until the atlas has drawn the unkeyed source (a request change
		// takes two ticks: render, then readback), the frame still holds
		// the keyed channel.
		const bool fresh = dock_->atlasFrame() >= pickFrame_ + 2;
		if (event->type() == QEvent::MouseMove) {
			// The swatch follows the colour under the cursor.
			const auto color =
				fresh ? preview_->colorAt(static_cast<QMouseEvent *>(event)->position().toPoint())
				      : std::nullopt;
			keyColor_->setIcon(swatchIcon(color.value_or(keyColorValue_)));
		} else if (event->type() == QEvent::MouseButtonPress) {
			auto *mouse = static_cast<QMouseEvent *>(event);
			dock_->selectChannel(channel_);
			if (mouse->button() == Qt::LeftButton) {
				const auto color = fresh ? preview_->colorAt(mouse->position().toPoint()) : std::nullopt;
				if (!color) {
					return true; // outside the picture, or not drawn yet: keep picking
				}
				mixer_->setKeyColor(channel_, colorToObs(*color));
				mixer_->setKeyEnabled(channel_, true);
			}
			swallowRelease_ = true;
			dock_->pickKeyColor(channel_, false);
			return true;
		} else if (event->type() == QEvent::ContextMenu) {
			return true;
		}
		return QFrame::eventFilter(watched, event);
	}

	void dragEnterEvent(QDragEnterEvent *event) override
	{
		if (event->mimeData()->hasFormat(kSourceMime) || event->mimeData()->hasFormat(kClipMime)) {
			event->acceptProposedAction();
		}
	}

	void dropEvent(QDropEvent *event) override
	{
		dock_->selectChannel(channel_);
		if (event->mimeData()->hasFormat(kClipMime)) {
			dock_->loadClip(channel_, QString::fromUtf8(event->mimeData()->data(kClipMime)));
		} else {
			mixer_->load(channel_, event->mimeData()->data(kSourceMime).toStdString());
		}
		event->acceptProposedAction();
	}

private:
	MixerDock *dock_;
	ChannelManager *mixer_;
	int channel_;
	QLabel *title_;
	QLabel *hint_;
	QComboBox *strip_;
	QLabel *pickup_;
	PreviewView *preview_;
	QComboBox *source_;
	QToolButton *reset_;
	QButtonGroup *fitGroup_;
	QWidget *transport_;
	QToolButton *playPause_;
	QSpinBox *speed_;
	QSlider *opacity_;
	QDial *hue_;
	QLabel *hueLabel_;
	QPushButton *mute_;
	QCheckBox *grid_;
	QSpinBox *gridW_;
	QSpinBox *gridH_;
	QCheckBox *distort_;
	QSlider *distortAmount_;
	QCheckBox *key_;
	QToolButton *keyColor_;
	QToolButton *keyPick_;
	QWidget *keyDetails_;
	QSlider *keySimilarity_;
	QSlider *keySmoothness_;
	QSlider *keySpill_;
	QColor keyColorValue_;
	bool picking_ = false;
	bool swallowRelease_ = false;
	uint64_t pickFrame_ = 0; // atlas frame when the pick started
	std::string sourceUuid_;
	std::string pickedSource_; // the source being sampled
	std::string keyColorType_;
	QString caption_;
	QComboBox *blend_;
	QSpinBox *transition_;
	QPushButton *sourceFx_;
};

// --- Dock --------------------------------------------------------------------

MixerDock::MixerDock(ChannelManager *mixer, MidiRouter *midi, QWidget *parent)
	: QWidget(parent),
	  mixer_(mixer),
	  midi_(midi),
	  atlas_(std::make_unique<PreviewAtlas>()),
	  repaintTimer_(new QTimer(this)),
	  hideTimer_(new QTimer(this)),
	  clips_(new ClipLibrary(this))
{
	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(4, 4, 4, 4);
	pages_ = new QStackedWidget;
	root->addWidget(pages_);

	// Setup page, shown until the collection has channels.
	auto *setup = new QWidget;
	auto *setupLayout = new QVBoxLayout(setup);
	setupIntro_ = new QLabel;
	setupIntro_->setWordWrap(true);
	setupLayout->addWidget(setupIntro_);
	arrangeDocks_ = new QCheckBox("Arrange the plugin's docks (mixer, library, master, Projection Mapping) afterwards");
	arrangeDocks_->setToolTip("Moves only this plugin's docks; Tools > Dock Layouts can undo it");
	setupLayout->addWidget(arrangeDocks_);
	auto *setupButtons = new QHBoxLayout;
	auto *setupButton = new QPushButton("Set up...");
	auto *setupSettings = new QPushButton("Settings...");
	setupButtons->addWidget(setupButton);
	setupButtons->addWidget(setupSettings);
	setupButtons->addStretch();
	setupLayout->addLayout(setupButtons);
	setupStatus_ = new QLabel;
	setupStatus_->setWordWrap(true);
	setupLayout->addWidget(setupStatus_);
	setupLayout->addStretch();
	pages_->addWidget(setup);
	connect(setupButton, &QPushButton::clicked, this, &MixerDock::runSetup);
	connect(setupSettings, &QPushButton::clicked, this, &MixerDock::openSettings);

	// Mixer page.
	auto *mix = new QWidget;
	auto *mixLayout = new QVBoxLayout(mix);
	mixLayout->setContentsMargins(0, 0, 0, 0);

	// Shown while learning MIDI, and briefly after.
	learnBanner_ = new QFrame;
	learnBanner_->setStyleSheet("background: #2196F3; color: white; border-radius: 3px;");
	auto *bannerLayout = new QHBoxLayout(learnBanner_);
	bannerLayout->setContentsMargins(8, 4, 4, 4);
	learnText_ = new QLabel;
	learnText_->setStyleSheet("color: white;");
	auto *cancelLearn = new QPushButton("Cancel");
	bannerLayout->addWidget(learnText_, 1);
	bannerLayout->addWidget(cancelLearn);
	learnBanner_->hide();
	mixLayout->addWidget(learnBanner_);
	learnedTimer_ = new QTimer(this);
	learnedTimer_->setSingleShot(true);
	learnedTimer_->setInterval(3000);
	connect(learnedTimer_, &QTimer::timeout, learnBanner_, &QWidget::hide);
	connect(cancelLearn, &QPushButton::clicked, midi_, &MidiRouter::cancelLearn);
	auto *escape = new QShortcut(QKeySequence(Qt::Key_Escape), this, nullptr, nullptr, Qt::ApplicationShortcut);
	escape->setEnabled(false);
	learnEscape_ = escape;
	connect(escape, &QShortcut::activated, this, [this] {
		midi_->cancelLearn();
		pickKeyColor(0, false); // a pick under way ends too
	});
	// A key colour pick ends on Escape only while the focus is in the dock,
	// so a dialog open meanwhile keeps its own Escape.
	pickEscape_ = new QShortcut(QKeySequence(Qt::Key_Escape), this, nullptr, nullptr, Qt::WidgetWithChildrenShortcut);
	pickEscape_->setEnabled(false);
	connect(pickEscape_, &QShortcut::activated, this, [this] { pickKeyColor(0, false); });
	connect(midi_, &MidiRouter::learnChanged, this, [this, cancelLearn] {
		const bool learning = midi_->learning();
		updateEscapes();
		cancelLearn->setVisible(learning);
		if (learning) {
			learnedTimer_->stop();
			learnText_->setText(QString("Learning %1: move a control on your controller (Esc to cancel)")
						    .arg(QString::fromStdString(midi::describe(*midi_->learnTarget()))));
			learnBanner_->show();
		} else if (!learnedTimer_->isActive()) {
			learnBanner_->hide();
		}
	});
	connect(midi_, &MidiRouter::learned, this, [this](const QString &description) {
		learnText_->setText("Learned " + description);
		learnBanner_->show();
		learnedTimer_->start();
	});

	auto *top = new QHBoxLayout;
	top->addWidget(new QLabel("Snapshots:"));
	snapshotBar_ = new QHBoxLayout;
	top->addLayout(snapshotBar_);
	auto *saveSnapshot = new QPushButton("+ Save");
	saveSnapshot->setToolTip("Save every channel's source, effects and blend mode as a snapshot");
	top->addWidget(saveSnapshot);
	top->addStretch();

	// Bank: which channels the controller's strips drive.
	bankBox_ = new QWidget;
	auto *bankLayout = new QHBoxLayout(bankBox_);
	bankLayout->setContentsMargins(0, 0, 0, 0);
	auto *bankDown = new QToolButton;
	bankDown->setText("◀");
	bankDown->setAutoRaise(true);
	auto *bankUp = new QToolButton;
	bankUp->setText("▶");
	bankUp->setAutoRaise(true);
	bankLabel_ = new QLabel;
	bankLayout->addWidget(bankDown);
	bankLayout->addWidget(bankLabel_);
	bankLayout->addWidget(bankUp);
	top->addWidget(bankBox_);
	connect(bankDown, &QToolButton::clicked, this, [this] { midi_->setBank(midi_->bank() - 1); });
	connect(bankUp, &QToolButton::clicked, this, [this] { midi_->setBank(midi_->bank() + 1); });
	attachMidi(bankDown, {{"", {midi::Param::BankDown}}});
	attachMidi(bankUp, {{"", {midi::Param::BankUp}}});

	midiStatus_ = new QLabel;
	midiStatus_->setEnabled(false);
	top->addWidget(midiStatus_);
	auto *midiButton = new QPushButton("MIDI...");
	midiButton->setToolTip("Controllers, profiles, mappings and a live monitor");
	top->addWidget(midiButton);
	connect(midiButton, &QPushButton::clicked, this, &MixerDock::openMidiDialog);

	auto *layoutButton = new QPushButton("Reset layout");
	layoutButton->setToolTip("Put the VJ docks and Projection Mapping back in the default arrangement (undo: "
				 "Tools > Dock Layouts)");
	top->addWidget(layoutButton);
	connect(layoutButton, &QPushButton::clicked, this, &MixerDock::resetLayoutRequested);

	statusLabel_ = new QLabel;
	statusLabel_->setEnabled(false);
	top->addWidget(statusLabel_);
	auto *settings = new QPushButton("Settings...");
	top->addWidget(settings);
	mixLayout->addLayout(top);
	connect(saveSnapshot, &QPushButton::clicked, this, [this] {
		bool ok = false;
		const QString name = QInputDialog::getText(
			this, "Save snapshot", "Name:", QLineEdit::Normal,
			QString("Snapshot %1").arg(mixer_->state().snapshots.size() + 1), &ok);
		if (ok && !name.trimmed().isEmpty()) {
			mixer_->saveSnapshot(name.trimmed().toStdString());
		}
	});
	connect(settings, &QPushButton::clicked, this, &MixerDock::openSettings);

	// The library and the master strip are docks of their own: each panel
	// is filled here, because they share this dock's atlas, MIDI hooks and
	// state, and added to OBS by the plugin.
	// Lanes, scrolling.
	auto *lanesScroll = new QScrollArea;
	lanesScroll->setWidgetResizable(true);
	lanesScroll->setFrameShape(QFrame::NoFrame);
	auto *lanesHost = new QWidget;
	lanesLayout_ = new QHBoxLayout(lanesHost);
	lanesLayout_->setContentsMargins(0, 0, 0, 0);
	lanesLayout_->addStretch();
	lanesScroll->setWidget(lanesHost);
	mixLayout->addWidget(lanesScroll, 1);

	// Master.
	auto *mp = new MasterPanel(this);
	masterPanel_ = mp;
	QWidget *master = mp->content();
	master->setMinimumWidth(160);
	auto *masterLayout = new QVBoxLayout(master);
	auto *faderRow = new QHBoxLayout;
	mp->fader = new QSlider(Qt::Vertical);
	mp->fader->setRange(0, 1000);
	mp->fader->setMinimumHeight(140);
	mp->fader->setToolTip("Master level (the Master filter, last on the mix scene)");
	faderRow->addWidget(mp->fader);
	mp->blackout = new QPushButton("Blackout");
	mp->blackout->setCheckable(true);
	mp->blackout->setMinimumHeight(60);
	mp->blackout->setToolTip("Fade the program to black; again to fade back. Bind \"VJ Mixer: Blackout\" in "
			      "Settings > Hotkeys");
	faderRow->addWidget(mp->blackout, 1, Qt::AlignTop);
	masterLayout->addLayout(faderRow);
	mp->rows = new QVBoxLayout;
	masterLayout->addLayout(mp->rows);
	masterLayout->addStretch();
	connect(mp->fader, &QSlider::valueChanged, this, [this](int v) { mixer_->setMasterLevel(v / 1000.0); });
	connect(mp->blackout, &QPushButton::clicked, this, [this] { mixer_->toggleBlackout(); });
	attachMidi(mp->fader, {{"", {midi::Param::MasterLevel}}});
	attachMidi(mp->blackout, {{"", {midi::Param::Blackout}}});

	// Library.
	auto *lib = new LibraryPanel(this);
	libraryPanel_ = lib;
	QWidget *library = lib->content();
	auto *libraryLayout = new QVBoxLayout(library);
	libraryLayout->setContentsMargins(0, 0, 0, 0);
	// Wraps onto more rows when the dock is narrow.
	auto *libraryTop = new FlowLayout;
	lib->filter = new QLineEdit;
	lib->filter->setPlaceholderText("Filter sources");
	lib->filter->setClearButtonEnabled(true);
	lib->filter->setMinimumWidth(120);
	libraryTop->addWidget(lib->filter);
	lib->live = new QCheckBox("Live library previews");
	lib->live->setToolTip("Off: tiles refresh about once a second and off-air captures may show black, "
				 "saving GPU");
	libraryTop->addWidget(lib->live);

	// Like OBS's Sources dock: add, remove, properties, filters. The theme
	// supplies the icons through the "class" property; the text shows if
	// it does not.
	auto toolButton = [&](const char *themeClass, const char *text, const char *tip) {
		auto *button = new QToolButton;
		button->setProperty("class", themeClass);
		button->setText(QString::fromUtf8(text));
		button->setToolTip(tip);
		button->setAutoRaise(true);
		libraryTop->addWidget(button);
		return button;
	};
	auto *add = toolButton("btn-tool icon-plus", "+", "Add a new source or an existing one to the library");
	lib->addMenu = new QMenu(add);
	add->setMenu(lib->addMenu);
	add->setPopupMode(QToolButton::InstantPopup);
	// The menu arrow would be drawn over the icon, which fills the button.
	add->setStyleSheet("QToolButton::menu-indicator { image: none; }");
	connect(lib->addMenu, &QMenu::aboutToShow, this, &MixerDock::populateAddMenu);
	lib->removeButton = toolButton("btn-tool icon-trash", "Remove", "Remove the selected source from the library");
	lib->propertiesButton = toolButton("btn-tool icon-gear", "Properties", "Properties of the selected source");
	lib->filtersButton = toolButton("btn-tool icon-filter", "Filters", "Filters of the selected source");
	connect(lib->removeButton, &QToolButton::clicked, this, [this] { removeFromLibrary(selectedSource_); });
	connect(lib->propertiesButton, &QToolButton::clicked, this,
		[this] { mixer_->openSourceProperties(selectedSource_); });
	connect(lib->filtersButton, &QToolButton::clicked, this, [this] {
		// A selected clip without a source yet gets one, so its filters can be set before it plays.
		if (selectedSource_.empty() && !selectedClip_.isEmpty()) {
			openClipFilters(selectedClip_);
		} else {
			mixer_->openSourceFiltersByUuid(selectedSource_);
		}
	});
	libraryLayout->addLayout(libraryTop);

	lib->empty = new QLabel("The library is empty. Use + to add a new source, an existing source or scene, "
				   "or a folder of clips, then drag it onto a lane.");
	lib->empty->setWordWrap(true);
	lib->empty->setEnabled(false);
	libraryLayout->addWidget(lib->empty);
	lib->scroll = new QScrollArea;
	lib->scroll->setWidgetResizable(true);
	// The scroll bars never come and go: a vertical bar appearing would
	// narrow the grid, change its column count and height, and hide the bar
	// again, a relayout loop that hangs the UI while docks are resized.
	lib->scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
	lib->scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	lib->host = new QWidget;
	lib->sectionsLayout = new QVBoxLayout(lib->host);
	lib->sectionsLayout->setContentsMargins(2, 2, 2, 2);
	lib->sectionsLayout->setSpacing(4);
	lib->sectionsLayout->addStretch();
	lib->scroll->setWidget(lib->host);
	// Always room for one whole tile across (so it never scrolls sideways)
	// and down, which is also how tall the library opens.
	// The slack is the grid's own margins and spacing around a tile.
	constexpr int kGridSlackX = 24, kGridSlackY = 12;
	lib->scroll->setMinimumSize(kTileBox.width() + 2 * lib->scroll->frameWidth() + kGridSlackX +
					       lib->scroll->verticalScrollBar()->sizeHint().width(),
				       kTileBox.height() + 2 * lib->scroll->frameWidth() + kGridSlackY);
	lib->scroll->viewport()->installEventFilter(this);
	libraryLayout->addWidget(lib->scroll, 1);

	// Batch analysis progress, under the tiles.
	lib->analysisBar = new QWidget;
	auto *analysisLayout = new QHBoxLayout(lib->analysisBar);
	analysisLayout->setContentsMargins(0, 0, 0, 0);
	lib->analysisLabel = new QLabel;
	lib->analysisLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	lib->analysisButton = new QPushButton("Cancel");
	analysisLayout->addWidget(lib->analysisLabel, 1);
	analysisLayout->addWidget(lib->analysisButton);
	lib->analysisBar->hide();
	libraryLayout->addWidget(lib->analysisBar);
	// Cancel while analysing; afterwards, dismiss the failures shown.
	connect(lib->analysisButton, &QPushButton::clicked, this, [this] {
		if (clips_->analysing()) {
			clips_->cancelAnalysis();
		} else {
			clips_->dismissAnalysisErrors();
		}
	});

	connect(clips_, &ClipLibrary::filesChanged, this, &MixerDock::rebuildLibrary);
	connect(clips_, &ClipLibrary::thumbnailReady, this, [this](const QString &path) {
		if (ClipTile *tile = clipTile(path)) {
			tile->setThumbnail(clips_->thumbnail(path));
		}
	});
	connect(clips_, &ClipLibrary::fileUpdated, this, [this](const QString &path) {
		// A Clip source of the file takes the new sidecar as its defaults.
		if (OBSSource source = mixer_->clipSourceFor(path)) {
			obs_source_update(source, nullptr);
		}
		refreshClipTiles();
	});
	connect(clips_, &ClipLibrary::analysisChanged, this, &MixerDock::updateAnalysisStatus);
	connect(mixer_, &ChannelManager::pendingLoadsChanged, this, &MixerDock::refreshLibraryBadges);
	connect(lib->filter, &QLineEdit::textChanged, this, [this] {
		layoutLibrary(true);
		updatePreviewRequests();
		updateShowing();
	});
	connect(lib->live, &QCheckBox::toggled, this, [this](bool live) {
		MixerSettings s = mixer_->state().settings;
		if (s.livePreviews != live) {
			s.livePreviews = live;
			mixer_->setSettings(s);
		}
		updatePreviewRequests();
		updateShowing();
	});

	pages_->addWidget(mix);

	// Rearranging docks hides and shows them in quick succession; only stop
	// previews (and release off-air captures) once a dock stays hidden. A
	// show never cancels the timer: switching tabs hides one VJ dock and
	// shows another, and the hidden one must still stop.
	hideTimer_->setSingleShot(true);
	hideTimer_->setInterval(1000);
	connect(hideTimer_, &QTimer::timeout, this, [this] {
		// Previews run for the docks that are still visible, and the atlas
		// while lanes or library are (the master strip has no previews).
		const bool lanes = isVisible();
		const bool library = libraryPanel_ && libraryPanel_->isVisible();
		const bool changed = lanes != lanesShown_ || library != libraryShown_;
		lanesShown_ = lanes;
		libraryShown_ = library;
		if (changed) {
			updatePreviewRequests();
		}
		setAtlasActive(lanes || library);
		updateShowing();
	});

	connect(repaintTimer_, &QTimer::timeout, this, [this] {
		if (atlas_->frame() == lastFrame_) {
			return;
		}
		lastFrame_ = atlas_->frame();
		frame_ = atlas_->latest();
		for (MixerLane *lane : lanes_) {
			lane->preview()->update();
		}
		for (LibraryTile *tile : tiles()) {
			if (tile->listed()) {
				tile->update();
			}
		}
	});

	connect(mixer_, &ChannelManager::stateReplaced, setupStatus_, &QLabel::clear);
	connect(mixer_, &ChannelManager::structureChanged, this, &MixerDock::onStructureChanged);
	connect(mixer_, &ChannelManager::controlsChanged, this, &MixerDock::refreshControls);
	connect(mixer_, &ChannelManager::masterChanged, this, &MixerDock::refreshMaster);
	connect(mixer_, &ChannelManager::snapshotsChanged, this, &MixerDock::rebuildSnapshots);
	connect(mixer_, &ChannelManager::canvasChanged, this, [this] { updatePreviewRequests(); });
	connect(midi_, &MidiRouter::configChanged, this, [this] {
		refreshMidi();
		refreshMidiStatus();
	});
	connect(midi_, &MidiRouter::portsChanged, this, &MixerDock::refreshMidiStatus);
	connect(midi_, &MidiRouter::monitorChanged, this, &MixerDock::refreshMidi);
	connect(midi_, &MidiRouter::laneSelected, this, &MixerDock::selectChannel);
	refreshMidiStatus();
	onStructureChanged();
	rebuildSnapshots();
}

uint64_t MixerDock::atlasFrame() const
{
	return lastFrame_; // the readback frame() holds
}

MixerDock::~MixerDock()
{
	// The panels may already be gone (OBS deletes docks in its own order);
	// tiles release their showing references when destroyed.
	for (MixerLane *lane : lanes_) {
		lane->preview()->setShowing(false);
	}
}

void MixerDock::showEvent(QShowEvent *event)
{
	QWidget::showEvent(event);
	noteShown(true, false);
}

void MixerDock::hideEvent(QHideEvent *event)
{
	QWidget::hideEvent(event);
	if (anyPicking()) {
		pickKeyColor(0, false);
	}
	// Hidden (closed or a background tab): no rendering, no readback.
	hideTimer_->start();
}

void MixerDock::freezeForExit()
{
	for (QWidget *w : {static_cast<QWidget *>(this), libraryPanel(), masterPanel()}) {
		if (w) {
			w->setUpdatesEnabled(false);
		}
	}
}

QWidget *MixerDock::libraryPanel() const
{
	return libraryPanel_;
}

QWidget *MixerDock::masterPanel() const
{
	return masterPanel_;
}

void MixerDock::noteShown(bool lanes, bool library)
{
	const bool changed = (lanes && !lanesShown_) || (library && !libraryShown_);
	lanesShown_ = lanesShown_ || lanes;
	libraryShown_ = libraryShown_ || library;
	if (lanesShown_ || libraryShown_) {
		setAtlasActive(true);
	}
	if (changed) {
		updatePreviewRequests();
	}
	updateShowing();
}

void MixerDock::setAtlasActive(bool active)
{
	if (active == atlasActive_) {
		return;
	}
	atlasActive_ = active;
	atlas_->setActive(active);
	if (active) {
		repaintTimer_->start(1000 / std::max(1, mixer_->state().settings.previewFps));
	} else {
		repaintTimer_->stop();
	}
}

void MixerDock::libraryGone()
{
	libraryPanel_ = nullptr;
	libraryShown_ = false;
	// Stop rendering the old tiles, and the atlas if no lanes show.
	updatePreviewRequests();
	setAtlasActive(lanesShown_);
}

void MixerDock::masterGone()
{
	masterPanel_ = nullptr;
}

const std::vector<LibraryTile *> &MixerDock::tiles() const
{
	static const std::vector<LibraryTile *> none;
	return libraryPanel_ ? libraryPanel_->tiles : none;
}

QString MixerDock::libraryFilterText() const
{
	return libraryPanel_ ? libraryPanel_->filter->text().trimmed() : QString();
}

bool MixerDock::eventFilter(QObject *watched, QEvent *event)
{
	// scroll is null while the constructor is still filling the panel.
	if (libraryPanel_ && libraryPanel_->scroll && watched == libraryPanel_->scroll->viewport() &&
	    event->type() == QEvent::Resize) {
		layoutLibrary(false);
	} else if (watched == libraryPanel_ || watched == masterPanel_) {
		if (event->type() == QEvent::Show) {
			noteShown(false, watched == libraryPanel_);
		} else if (event->type() == QEvent::Hide) {
			hideTimer_->start();
		}
	}
	return QWidget::eventFilter(watched, event);
}

void MixerDock::selectChannel(int channel)
{
	selected_ = channel;
	for (MixerLane *lane : lanes_) {
		lane->setSelected(lane->channel() == channel);
	}
}

void MixerDock::loadIntoSelected(const std::string &uuid)
{
	mixer_->load(selected_, uuid);
}

void MixerDock::loadClip(int channel, const QString &path)
{
	OBSSource source = mixer_->clipSourceFor(path);
	if (!source) {
		source = mixer_->createClipSource(path);
	}
	if (!source) {
		QMessageBox::warning(this, "VJ Library", "Could not make a Clip source for " + path);
		return;
	}
	const std::string uuid = obs_source_get_uuid(source);
	if (selectedClip_ == path) {
		selectedSource_ = uuid;
		updateLibraryButtons();
	}
	mixer_->load(channel, uuid);
}

void MixerDock::openClipFilters(const QString &path)
{
	OBSSource source = mixer_->clipSourceFor(path);
	if (!source) {
		source = mixer_->createClipSource(path);
	}
	if (!source) {
		QMessageBox::warning(this, "VJ Library", "Could not make a Clip source for " + path);
		return;
	}
	mixer_->openSourceFiltersByUuid(obs_source_get_uuid(source));
}

void MixerDock::runSetup()
{
	QString report;
	if (mixer_->setUp(&report)) {
		setupStatus_->clear();
		if (arrangeDocks_->isChecked()) {
			emit resetLayoutRequested();
		} else {
			emit panelsRequested();
		}
		report.append("\n\nThe source library and master fader are the VJ Library and VJ Master docks "
			      "(Docks menu).");
		QMessageBox::information(this, "VJ Mixer", report);
	} else {
		// Stays on the setup page while the problem is fixed.
		setupStatus_->setText(report);
	}
}

void MixerDock::onStructureChanged()
{
	const MixerState &state = mixer_->state();
	pages_->setCurrentIndex(state.configured ? 1 : 0);
	if (!state.configured && introScene_ != state.settings.mixScene) {
		introScene_ = state.settings.mixScene;
		setupIntro_->setText(
		QString("The VJ Mixer binds hardware and the dock to stable channels (CH 1, CH 2, ...) and loads "
			"sources into them from a library, so swapping a source never needs a MIDI remap.\n\n"
			"Set up adds a mix scene (\"%1\") with empty channels and a \"VJ Library\" scene next to "
			"your existing scenes. The program is not switched (in studio mode the mix scene is previewed). "
			"Nothing you have is changed or removed; if scenes with those names already exist, setup "
			"stops.")
			.arg(QString::fromStdString(state.settings.mixScene)));
	}
	if (LibraryPanel *lib = libraryPanel_) {
		lib->setCurrentIndex(state.configured ? 1 : 0);
		QSignalBlocker block(lib->live);
		lib->live->setChecked(state.settings.livePreviews);
	}
	if (masterPanel_) {
		masterPanel_->setCurrentIndex(state.configured ? 1 : 0);
	}
	if (atlasActive_) {
		repaintTimer_->setInterval(1000 / std::max(1, state.settings.previewFps));
	}
	atlas_->setFps(state.settings.previewFps);

	QStringList status;
	if (!mixer_->shaderFilterAvailable()) {
		status << "obs-shaderfilter not installed: grid and distort are off";
	} else {
		if (!mixer_->gridShaderFound()) {
			status << "grid shader not found";
		}
		if (!mixer_->distortShaderFound()) {
			status << "distort shader not found";
		}
	}
	statusLabel_->setText(status.join("; "));

	rebuildLanes();
	rebuildLibrary();
	rebuildMaster();
	updatePreviewRequests();
	updateShowing();
	refreshControls();
}

void MixerDock::rebuildLanes()
{
	const std::vector<int> order = mixer_->configured() ? mixer_->laneOrder() : std::vector<int>{};
	if (order != laneOrder_) {
		for (MixerLane *lane : lanes_) {
			lane->preview()->setShowing(false);
			delete lane;
		}
		lanes_.clear();
		updateEscapes();
		laneOrder_ = order;
		for (int ch : order) {
			auto *lane = new MixerLane(this, mixer_, ch);
			lanesLayout_->insertWidget(lanesLayout_->count() - 1, lane);
			lanes_.push_back(lane);
		}
		if (std::find(order.begin(), order.end(), selected_) == order.end() && !order.empty()) {
			selected_ = order.front();
		}
		selectChannel(selected_);
	}

	std::vector<std::pair<std::string, QString>> sources;
	for (const OBSSource &source : mixer_->librarySources()) {
		sources.emplace_back(obs_source_get_uuid(source), QString::fromUtf8(obs_source_get_name(source)));
	}
	for (MixerLane *lane : lanes_) {
		lane->setSources(sources);
	}
	updateLanePreviews();
}

void MixerDock::updateLanePreviews()
{
	bool changed = false;
	for (MixerLane *lane : lanes_) {
		OBSSource source;
		if (lane->picking()) {
			source = mixer_->keySampleSource(lane->channel());
			if (!source) {
				lane->setPicking(false); // the source left the channel
			}
		}
		if (!lane->picking()) {
			source = mixer_->previewSource(lane->channel());
		}
		OBSSourceAutoRelease current = obs_weak_source_get_source(lane->preview()->source());
		if (current.Get() != source.Get()) {
			lane->preview()->setSource(source);
			changed = true;
		}
	}
	if (changed) {
		updatePreviewRequests();
		updateShowing();
		updateEscapes();
	}
}

void MixerDock::pickKeyColor(int channel, bool picking)
{
	for (MixerLane *lane : lanes_) {
		// One lane at a time.
		if (lane->picking() && (lane->channel() != channel || !picking)) {
			lane->setPicking(false);
		} else if (lane->channel() == channel && picking) {
			lane->setPicking(true);
		}
	}
	updateEscapes();
	updateLanePreviews();
}

void MixerDock::updateEscapes()
{
	// Never both: two enabled shortcuts on one key make neither fire.
	const bool learning = midi_->learning();
	learnEscape_->setEnabled(learning);
	pickEscape_->setEnabled(anyPicking() && !learning);
}

bool MixerDock::anyPicking() const
{
	return std::any_of(lanes_.begin(), lanes_.end(), [](const MixerLane *lane) { return lane->picking(); });
}

namespace {

LibraryGroup groupOf(obs_source_t *source)
{
	const char *id = obs_source_get_unversioned_id(source);
	const bool scene = obs_source_get_type(source) == OBS_SOURCE_TYPE_SCENE;
	const SourceIcon icon = id ? (SourceIcon)obs_source_get_icon_type(id) : SourceIcon::Unknown;
	return classifyLibrarySource(id ? id : "", icon, scene);
}

// Windows and macOS file systems ignore case (by default, on macOS).
#if defined(_WIN32) || defined(__APPLE__)
QString pathKey(const QString &path)
{
	return path.toLower();
}
#else
QString pathKey(const QString &path)
{
	return path;
}
#endif

} // namespace

static_assert((int)SourceIcon::ProcessAudioOutput == OBS_ICON_TYPE_PROCESS_AUDIO_OUTPUT &&
		      (int)SourceIcon::Media == OBS_ICON_TYPE_MEDIA && (int)SourceIcon::Camera == OBS_ICON_TYPE_CAMERA,
	      "SourceIcon must mirror obs_icon_type");

void MixerDock::rebuildLibrary()
{
	// On the next event loop turn: a rebuild deletes tiles, and the load
	// that asked for it (a new Clip source) may come from a tile's own
	// mouse or menu handler.
	if (libraryRebuildQueued_) {
		return;
	}
	libraryRebuildQueued_ = true;
	QMetaObject::invokeMethod(
		this,
		[this] {
			libraryRebuildQueued_ = false;
			if (libraryMenus_ > 0) {
				libraryRebuildWaiting_ = true; // runs when the menu closes
				return;
			}
			rebuildLibraryNow();
			updatePreviewRequests();
			updateShowing();
		},
		Qt::QueuedConnection);
}

void MixerDock::rebuildLibraryNow()
{
	LibraryPanel *lib = libraryPanel_;
	if (!lib) {
		return;
	}
	const bool configured = mixer_->configured();
	const std::vector<OBSSource> sources = configured ? mixer_->librarySources() : std::vector<OBSSource>{};
	const std::vector<ClipFile> &files = clips_->files();
	std::vector<std::string> keys;
	for (const OBSSource &source : sources) {
		keys.push_back(std::string(obs_source_get_uuid(source)) + "\n" + obs_source_get_name(source) + "\n" +
			       ChannelManager::clipFile(source).toStdString());
	}
	for (const QString &folder : clips_->folders()) {
		keys.push_back("folder\n" + folder.toStdString());
	}
	for (const ClipFile &file : files) {
		keys.push_back("clip\n" + file.path.toStdString() + "\n" + file.label.toStdString());
	}
	if (keys != lib->keys) {
		lib->keys = keys;
		for (LibraryTile *tile : lib->tiles) {
			tile->setShowing(false);
		}
		for (LibrarySection *section : lib->sections) {
			// Later, with its tiles: a rebuild can run inside a tile's or
			// header's context menu (QMenu::exec's nested loop), which
			// returns into that widget.
			section->hide();
			lib->sectionsLayout->removeWidget(section);
			section->deleteLater();
		}
		lib->sections.clear();
		lib->tiles.clear();
		lib->clipTiles.clear();

		std::array<LibrarySection *, kLibraryGroupCount> groups{};
		for (int g = 0; g < kLibraryGroupCount; ++g) {
			const LibraryGroup group = (LibraryGroup)g;
			auto *section = new LibrarySection(this, libraryGroupKey(group), libraryGroupLabel(group), 0);
			groups[(size_t)g] = section;
			lib->sections.push_back(section);
			lib->sectionsLayout->insertWidget(lib->sectionsLayout->count() - 1, section);
		}
		LibrarySection *clipsSection = groups[(size_t)LibraryGroup::Clips];
		clipsSection->alwaysShown = true;
		clipsSection->setHeaderTip("Clips from your clip folders, and clip and media sources. Right-click to add "
					   "a folder or analyse clips without a tempo.");

		// Clip folders, then their subfolders, nested.
		std::map<QString, LibrarySection *> folderSections; // root + "\n" + subfolder
		auto folderSection = [&](const QString &root, const QString &subfolder) {
			std::function<LibrarySection *(const QString &)> get = [&](const QString &sub) {
				auto it = folderSections.find(root + "\n" + sub);
				if (it != folderSections.end()) {
					return it->second;
				}
				LibrarySection *parent = clipsSection;
				QString title = QFileInfo(root).fileName();
				if (title.isEmpty()) {
					title = root; // a drive root
				}
				if (!sub.isEmpty()) {
					const int slash = sub.lastIndexOf('/');
					parent = get(slash < 0 ? QString() : sub.left(slash));
					title = sub.mid(slash + 1);
				}
				auto *section = new LibrarySection(this, "clips:" + root + (sub.isEmpty() ? "" : "/" + sub),
								   title, parent->depth + 1);
				section->root = root;
				section->subfolder = sub;
				section->setHeaderTip(QDir::toNativeSeparators(sub.isEmpty() ? root : root + "/" + sub));
				parent->addChild(section);
				folderSections[root + "\n" + sub] = section;
				return section;
			};
			return get(subfolder);
		};
		for (const QString &root : clips_->folders()) {
			LibrarySection *section = folderSection(root, {});
			if (!QFileInfo(root).isDir()) {
				section->setHint("Folder not found.");
			}
		}

		// Library Clip sources that play a listed file are shown as its clip.
		std::map<QString, std::string> clipSources; // path key -> source uuid
		std::map<QString, const ClipFile *> filesByKey;
		for (const ClipFile &file : files) {
			filesByKey.emplace(pathKey(file.path), &file);
		}
		std::vector<OBSSource> unclaimed;
		for (const OBSSource &source : sources) {
			const QString key = pathKey(ChannelManager::clipFile(source));
			if (!key.isEmpty() && filesByKey.count(key) && !clipSources.count(key)) {
				clipSources[key] = obs_source_get_uuid(source);
			} else {
				unclaimed.push_back(source);
			}
		}
		for (const ClipFile &file : files) {
			LibrarySection *section = folderSection(file.root, file.subfolder);
			auto *tile = new ClipTile(this, file);
			auto it = clipSources.find(pathKey(file.path));
			if (it != clipSources.end()) {
				tile->setSourceUuid(it->second);
			}
			tile->setProperty("filterText", file.name + " " + file.label + " " + file.subfolder);
			section->items.push_back(tile);
			lib->clipTiles.push_back(tile);
		}

		LibrarySection *otherClips = nullptr;
		for (const OBSSource &source : unclaimed) {
			const LibraryGroup group = groupOf(source);
			LibrarySection *section = groups[(size_t)group];
			if (group == LibraryGroup::Clips) {
				if (!otherClips) {
					otherClips = new LibrarySection(this, "clips:sources", "Clip and media sources", 1);
					otherClips->setHeaderTip("Clip and media sources in the library whose file is not in a "
								 "clip folder");
					clipsSection->addChild(otherClips);
				}
				section = otherClips;
			}
			auto *tile = new LibraryTile(this, source);
			tile->setProperty("filterText", tile->name());
			section->items.push_back(tile);
			lib->tiles.push_back(tile);
		}
		if (clips_->folders().isEmpty()) {
			clipsSection->setHint("Right-click Clips, or use + > Add clip folder, to browse a folder of "
					      "video clips.");
		}

		// Collapsed state, and parent widgets for the tiles.
		std::function<void(LibrarySection *)> init = [&](LibrarySection *section) {
			section->setExpanded(!clips_->collapsed(section->key));
			for (QWidget *item : section->items) {
				item->setParent(section);
			}
			for (LibrarySection *child : section->children) {
				init(child);
			}
		};
		for (LibrarySection *section : lib->sections) {
			init(section);
		}
		layoutLibrary(true);
	}
	// Tempos and thumbnails change without the list changing.
	refreshClipTiles();
	if (selectedClip_.isEmpty() &&
	    std::none_of(lib->tiles.begin(), lib->tiles.end(), [this](LibraryTile *t) { return t->uuid() == selectedSource_; })) {
		selectedSource_.clear();
	}
	if (!selectedClip_.isEmpty()) {
		ClipTile *tile = clipTile(selectedClip_);
		if (!tile) {
			selectedClip_.clear();
			selectedSource_.clear();
		} else {
			selectedSource_ = tile->sourceUuid();
		}
	}
	lib->empty->setVisible(configured && lib->tiles.empty() && lib->clipTiles.empty() && clips_->folders().isEmpty());
	updateLibraryButtons();
	refreshLibraryBadges();
}

void MixerDock::refreshLibraryBadges()
{
	LibraryPanel *lib = libraryPanel_;
	if (!lib) {
		return;
	}
	const std::map<int, std::string> pending = mixer_->pendingLoads();
	// Which channels each source is loaded in, and which it is waiting for.
	auto badges = [&](const std::string &uuid, QString &loaded, QString &waiting) {
		QStringList channels, next;
		if (!uuid.empty()) {
			for (int ch : mixer_->channelsWithSource(uuid)) {
				channels << QString::number(ch);
			}
			for (const auto &[ch, id] : pending) {
				if (id == uuid) {
					next << QString::number(ch);
				}
			}
		}
		loaded = channels.isEmpty() ? QString() : "CH " + channels.join(",");
		waiting = next.isEmpty() ? QString() : "next CH " + next.join(",");
	};
	QString loaded, waiting;
	for (LibraryTile *tile : lib->tiles) {
		badges(tile->uuid(), loaded, waiting);
		tile->setBadge(loaded, waiting);
	}
	for (ClipTile *tile : lib->clipTiles) {
		badges(tile->sourceUuid(), loaded, waiting);
		tile->setBadge(loaded, waiting);
	}
}

ClipTile *MixerDock::clipTile(const QString &path) const
{
	if (!libraryPanel_) {
		return nullptr;
	}
	for (ClipTile *tile : libraryPanel_->clipTiles) {
		if (tile->path() == path) {
			return tile;
		}
	}
	return nullptr;
}

void MixerDock::refreshClipTiles()
{
	LibraryPanel *lib = libraryPanel_;
	if (!lib) {
		return;
	}
	for (ClipTile *tile : lib->clipTiles) {
		const ClipFile *file = clips_->file(tile->path());
		if (!file) {
			continue;
		}
		tile->setThumbnail(clips_->thumbnail(file->path));
		// Values set on a Clip source win over the sidecar. Only those: the
		// source's defaults come from the sidecar too, but obs_source_update
		// applies them on the next video tick, so right after an analysis
		// they are still the old ones, and the library already has the new.
		double bpm = file->bpm, multiplier = file->multiplier;
		bool known = file->analysed;
		if (!tile->sourceUuid().empty()) {
			OBSSourceAutoRelease source = obs_get_source_by_uuid(tile->sourceUuid().c_str());
			if (source) {
				OBSDataAutoRelease settings = obs_source_get_settings(source);
				if (obs_data_has_user_value(settings, "bpm")) {
					bpm = obs_data_get_double(settings, "bpm");
				}
				if (obs_data_has_user_value(settings, "bpm_multiplier")) {
					multiplier = obs_data_get_double(settings, "bpm_multiplier");
				}
				known = known || bpm > 0.0;
			}
		}
		const double effective = bpm * multiplier;
		if (clips_->queuedForAnalysis(file->path)) {
			tile->setTempo(clips_->analysisCurrent() == file->path ? "analysing..." : "queued", kPendingColor,
				       "Waiting for analysis");
		} else if (effective > 0.0) {
			const QString tip = multiplier == 1.0
						    ? QString("%1 BPM").arg(bpm, 0, 'f', 2)
						    : QString("%1 BPM (%2 x %3)").arg(effective, 0, 'f', 2).arg(bpm, 0, 'f', 2).arg(multiplier);
			tile->setTempo(QString::number(effective, 'f', 1) + " BPM", QColor(0, 0, 0, 170), tip);
		} else if (known) {
			tile->setTempo("no tempo", QColor(0, 0, 0, 170), "Analysed: no tempo found; plays free");
		} else {
			tile->setTempo("? BPM", QColor(90, 90, 90, 200), "No tempo yet: right-click to analyse");
		}
	}
}

void MixerDock::updateAnalysisStatus()
{
	if (LibraryPanel *lib = libraryPanel_) {
		const bool analysing = clips_->analysing();
		const QStringList &errors = clips_->analysisErrors();
		lib->analysisBar->setVisible(analysing || !errors.isEmpty());
		QString text;
		if (analysing) {
			text = QString("Analysing %1 of %2")
				       .arg(std::min(clips_->analysisDone() + 1, clips_->analysisTotal()))
				       .arg(clips_->analysisTotal());
			const QString current = clips_->analysisCurrent();
			if (!current.isEmpty()) {
				text += ": " + QFileInfo(current).completeBaseName();
			}
			if (!errors.isEmpty()) {
				text += QString(" (%1 failed)").arg(errors.size());
			}
		} else {
			text = errors.size() == 1 ? "Could not analyse " + errors.front()
						  : QString("%1 clips could not be analysed (hover for why)").arg(errors.size());
		}
		lib->analysisLabel->setText(text);
		lib->analysisLabel->setToolTip(errors.join("\n"));
		lib->analysisButton->setText(analysing ? "Cancel" : "Dismiss");
		lib->analysisButton->setToolTip(analysing ? "Stop analysing clips" : "Hide this message");
	}
	refreshClipTiles();
}

void MixerDock::layoutLibrary(bool force)
{
	LibraryPanel *lib = libraryPanel_;
	if (!lib) {
		return;
	}
	// Columns from the viewport, which (with fixed scroll bars) does not
	// depend on the sections' own size; regrid only when a count changes.
	const QMargins margins = lib->sectionsLayout->contentsMargins();
	const int viewport = lib->scroll->viewport()->width() - margins.left() - margins.right();
	auto columnsAt = [&](const LibrarySection *section) {
		const int spacing = std::max(0, section->grid->spacing());
		const QMargins m = section->grid->contentsMargins();
		const int available = viewport - section->depth * kSectionIndent - m.left() - m.right();
		return std::max(1, (available + spacing) / (kTileBox.width() + spacing));
	};
	if (!force) {
		std::function<bool(const LibrarySection *)> changed = [&](const LibrarySection *section) {
			if (columnsAt(section) != section->columns) {
				return true;
			}
			return std::any_of(section->children.begin(), section->children.end(), changed);
		};
		if (std::none_of(lib->sections.begin(), lib->sections.end(), changed)) {
			return;
		}
	}

	const QString filter = libraryFilterText();
	const bool filtering = !filter.isEmpty();
	// Lays a section out; returns how many of its tiles (and its
	// children's) match the filter.
	std::function<int(LibrarySection *, bool)> place = [&](LibrarySection *section, bool parentOpen) {
		const int columns = columnsAt(section);
		section->columns = columns;
		while (section->grid->count() > 0) {
			delete section->grid->takeAt(0);
		}
		const bool open = parentOpen && (section->expanded() || filtering);
		int index = 0;
		for (QWidget *item : section->items) {
			const bool match = !filtering || item->property("filterText").toString().contains(filter, Qt::CaseInsensitive);
			item->setVisible(match);
			if (match) {
				section->grid->addWidget(item, index / columns, index % columns);
				++index;
			}
			if (auto *tile = dynamic_cast<LibraryTile *>(item)) {
				tile->setListed(match && open);
			}
		}
		int count = index;
		for (LibrarySection *child : section->children) {
			count += place(child, open);
		}
		const bool folder = !section->root.isEmpty() && section->subfolder.isEmpty();
		section->setVisible(count > 0 || (!filtering && (section->alwaysShown || folder || section->hasHint())));
		section->showState(section->expanded() || filtering, count);
		return count;
	};
	for (LibrarySection *section : lib->sections) {
		place(section, true);
	}
}

void MixerDock::updatePreviewRequests()
{
	const QSize canvas = mixer_->canvasSize();
	const int laneHeight = canvas.isEmpty() ? kLanePreviewWidth * 3 / 4
						 : std::max(1, kLanePreviewWidth * canvas.height() / canvas.width());
	const bool live = mixer_->state().settings.livePreviews;

	std::vector<PreviewAtlas::Request> requests;
	std::vector<PreviewView *> views;
	for (MixerLane *lane : lanes_) {
		if (!lanesShown_) {
			lane->preview()->setAtlasRect({});
			continue;
		}
		requests.push_back({lane->preview()->source(), QSize(kLanePreviewWidth, laneHeight), true});
		views.push_back(lane->preview());
	}
	for (LibraryTile *tile : tiles()) {
		if (libraryShown_ && tile->listed()) {
			requests.push_back({tile->source(), kTileBox, live});
			views.push_back(tile);
		} else {
			tile->setAtlasRect({});
		}
	}
	const std::vector<QRect> rects = atlas_->setRequests(std::move(requests));
	// The new layout is rendered on the next tick and read back on the one
	// after (as for a key colour pick).
	const uint64_t ready = atlas_->frame() + 2;
	for (size_t i = 0; i < views.size() && i < rects.size(); ++i) {
		views[i]->setAtlasRect(rects[i], ready);
	}
}

void MixerDock::updateShowing()
{
	const bool live = mixer_->state().settings.livePreviews;
	for (MixerLane *lane : lanes_) {
		lane->preview()->setShowing(lanesShown_);
	}
	for (LibraryTile *tile : tiles()) {
		tile->setShowing(libraryShown_ && live && tile->listed());
	}
}

void MixerDock::refreshControls()
{
	if (!mixer_->configured()) {
		return;
	}
	const bool shaders = mixer_->shaderFilterAvailable();
	QString shaderTip;
	if (!shaders) {
		shaderTip = "Needs the obs-shaderfilter plugin";
	} else {
		const auto shown = [](const std::string &path, const char *builtIn) {
			return path.empty() ? QString(builtIn) : QString::fromStdString(path);
		};
		shaderTip = QString("Shader file not found:\n%1\n%2\n(set the paths in the mixer settings)")
				    .arg(shown(mixer_->gridShaderPath(), "(the plugin's repeat-grid.shader is missing)"),
					 shown(mixer_->distortShaderPath(), "(obs-shaderfilter's VHS.shader is missing)"));
	}
	for (MixerLane *lane : lanes_) {
		lane->refresh(mixer_->controls(lane->channel()), shaderTip);
	}
	if (anyPicking()) {
		updateLanePreviews(); // a pick that lost its source ends
	}
	refreshMidi();
	// Badges follow assignments (and keep loads still waiting).
	refreshLibraryBadges();
}

void MixerDock::rebuildMaster()
{
	MasterPanel *mp = masterPanel_;
	if (!mp) {
		return;
	}
	std::vector<std::string> names;
	const std::vector<MasterFilter> filters = mixer_->configured() ? mixer_->masterFilters()
								       : std::vector<MasterFilter>{};
	for (const MasterFilter &f : filters) {
		names.push_back(f.name + "\n" + f.key);
	}
	if (names == mp->names) {
		refreshMaster();
		return;
	}
	mp->names = names;
	while (QLayoutItem *item = mp->rows->takeAt(0)) {
		delete item->widget();
		delete item;
	}
	for (const MasterFilter &f : filters) {
		auto *row = new QWidget;
		row->setObjectName(QString::fromStdString(f.name));
		auto *layout = new QVBoxLayout(row);
		layout->setContentsMargins(0, 2, 0, 2);
		auto *enabled = new QCheckBox(QString::fromStdString(f.name));
		enabled->setObjectName("enabled");
		layout->addWidget(enabled);
		const std::string name = f.name;
		connect(enabled, &QCheckBox::toggled, this,
			[this, name](bool on) { mixer_->setMasterFilterEnabled(name, on); });
		attachMidi(enabled, {{"", {midi::Param::MasterFilterEnabled, 0, name}}});
		if (!f.key.empty()) {
			auto *slider = new QSlider(Qt::Horizontal);
			slider->setObjectName("value");
			// Sliders are integers: 100 steps per unit for small ranges.
			const double step = f.integer || f.maximum - f.minimum > 50 ? 1.0 : 0.01;
			slider->setProperty("step", step);
			slider->setRange((int)std::lround(f.minimum / step), (int)std::lround(f.maximum / step));
			slider->setToolTip(QString::fromStdString(f.key));
			layout->addWidget(slider);
			connect(slider, &QSlider::valueChanged, this,
				[this, name, step](int v) { mixer_->setMasterFilterValue(name, v * step); });
			attachMidi(slider, {{"", {midi::Param::MasterFilterValue, 0, name}}});
		}
		mp->rows->addWidget(row);
	}
	refreshMidi();
	refreshMaster();
}

void MixerDock::refreshMaster()
{
	MasterPanel *mp = masterPanel_;
	if (!mp) {
		return;
	}
	if (!mp->fader->isSliderDown()) {
		QSignalBlocker block(mp->fader);
		mp->fader->setValue((int)std::lround(mixer_->masterLevel() * 1000));
	}
	{
		QSignalBlocker block(mp->blackout);
		mp->blackout->setChecked(mixer_->blackedOut());
	}
	if (!mixer_->configured()) {
		return;
	}
	const std::vector<MasterFilter> filters = mixer_->masterFilters();
	std::vector<std::string> names;
	for (const MasterFilter &f : filters) {
		names.push_back(f.name + "\n" + f.key);
	}
	if (names != mp->names) {
		rebuildMaster();
		return;
	}
	for (int i = 0; i < mp->rows->count() && i < (int)filters.size(); ++i) {
		QWidget *row = mp->rows->itemAt(i)->widget();
		if (auto *enabled = row->findChild<QCheckBox *>("enabled")) {
			QSignalBlocker block(enabled);
			enabled->setChecked(filters[(size_t)i].enabled);
		}
		if (auto *slider = row->findChild<QSlider *>("value"); slider && !slider->isSliderDown()) {
			QSignalBlocker block(slider);
			slider->setValue((int)std::lround(filters[(size_t)i].value / slider->property("step").toDouble()));
		}
	}
}

void MixerDock::rebuildSnapshots()
{
	while (QLayoutItem *item = snapshotBar_->takeAt(0)) {
		delete item->widget();
		delete item;
	}
	const std::vector<Snapshot> &snapshots = mixer_->state().snapshots;
	for (int i = 0; i < (int)snapshots.size(); ++i) {
		auto *button = new QPushButton(QString::fromStdString(snapshots[(size_t)i].name));
		button->setToolTip(QString("Click to recall%1. Right-click to save over, rename or delete.")
					   .arg(i < 8 ? QString(" (hotkey \"VJ Mixer: Recall snapshot %1\")").arg(i + 1)
						      : QString()));
		button->setContextMenuPolicy(Qt::CustomContextMenu);
		connect(button, &QPushButton::clicked, this, [this, i] { mixer_->recallSnapshot(i); });
		const std::vector<MidiHookTarget> recall = {{"", {midi::Param::RecallSnapshot, 0, "", i + 1}}};
		attachMidi(button, recall, false);
		connect(button, &QPushButton::customContextMenuRequested, this, [this, i, button, recall](const QPoint &pos) {
			QMenu menu;
			QAction *save = menu.addAction("Save over");
			QAction *rename = menu.addAction("Rename...");
			QAction *remove = menu.addAction("Delete");
			menu.addSeparator();
			addMidiActions(&menu, recall);
			QAction *chosen = menu.exec(button->mapToGlobal(pos));
			if (chosen == save) {
				mixer_->overwriteSnapshot(i);
			} else if (chosen == rename) {
				bool ok = false;
				const QString name = QInputDialog::getText(this, "Rename snapshot", "Name:",
									   QLineEdit::Normal, button->text(), &ok);
				if (ok && !name.trimmed().isEmpty()) {
					mixer_->renameSnapshot(i, name.trimmed().toStdString());
				}
			} else if (chosen == remove) {
				mixer_->deleteSnapshot(i);
			}
		});
		snapshotBar_->addWidget(button);
	}
	refreshMidi();
}

void MixerDock::openSettings()
{
	MixerSettings s = mixer_->state().settings;
	QDialog dialog(this);
	dialog.setWindowTitle("VJ Mixer settings");
	auto *form = new QFormLayout(&dialog);

	auto *mixScene = new QComboBox;
	mixScene->setEditable(true);
	char **names = obs_frontend_get_scene_names();
	for (char **name = names; name && *name; ++name) {
		mixScene->addItem(QString::fromUtf8(*name));
	}
	bfree(names);
	mixScene->setCurrentText(QString::fromStdString(s.mixScene));
	form->addRow("Mix scene", mixScene);

	auto pathRow = [&](const std::string &value, const char *builtIn) {
		auto *edit = new QLineEdit(QString::fromStdString(value));
		edit->setPlaceholderText(builtIn);
		edit->setToolTip("Leave empty for the built-in shader");
		auto *browse = new QPushButton("Browse...");
		auto *row = new QHBoxLayout;
		row->addWidget(edit, 1);
		row->addWidget(browse);
		connect(browse, &QPushButton::clicked, &dialog, [edit, &dialog] {
			const QString file = QFileDialog::getOpenFileName(&dialog, "Shader", edit->text(),
									  "Shaders (*.shader *.effect);;All files (*)");
			if (!file.isEmpty()) {
				edit->setText(QDir::fromNativeSeparators(file));
			}
		});
		return std::make_pair(edit, row);
	};
	auto [grid, gridRow] = pathRow(s.gridShader, "Built in (Repeat Grid)");
	form->addRow("Grid shader", gridRow);
	auto [distort, distortRow] = pathRow(s.distortShader, "Built in (obs-shaderfilter's VHS)");
	form->addRow("Distort shader", distortRow);

	auto *count = new QSpinBox;
	count->setRange(1, kMaxChannels);
	count->setValue(s.channelCount);
	count->setToolTip("Channels 1-6 follow F1-F6 / K1-K6; more are mouse only. Lowering the count keeps "
			  "the extra channel scenes but hides their lanes.");
	form->addRow("Channels", count);

	auto *transition = new QSpinBox;
	transition->setRange(0, 10000);
	transition->setSingleStep(100);
	transition->setSuffix(" ms");
	transition->setSpecialValueText("cut");
	transition->setValue(s.transitionMs);
	form->addRow("Default crossfade on swap", transition);

	auto *blackout = new QSpinBox;
	blackout->setRange(0, 10000);
	blackout->setSingleStep(100);
	blackout->setSuffix(" ms");
	blackout->setSpecialValueText("hard cut");
	blackout->setValue(s.blackoutMs);
	form->addRow("Blackout fade", blackout);

	auto *fps = new QSpinBox;
	fps->setRange(1, 60);
	fps->setSuffix(" fps");
	fps->setValue(s.previewFps);
	form->addRow("Preview rate", fps);

	auto *live = new QCheckBox("Live library previews");
	live->setChecked(s.livePreviews);
	form->addRow(live);
	auto *defaultFit = new QComboBox;
	defaultFit->addItem("Stretch to the output", (int)FitMode::Stretch);
	defaultFit->addItem("Fill the output (crop the overflow)", (int)FitMode::Fill);
	defaultFit->addItem("Fit inside the output (letterbox)", (int)FitMode::Fit);
	defaultFit->setCurrentIndex(std::max(0, defaultFit->findData((int)s.defaultFit)));
	defaultFit->setToolTip("How sources new to the library, and sources reset from a lane, fill the output");
	form->addRow("New and reset sources", defaultFit);

	auto *levels = new QCheckBox("Snapshots include opacity and mute");
	levels->setChecked(s.snapshotsIncludeLevels);
	levels->setToolTip("Off: recalling a snapshot never fights the physical faders");
	form->addRow(levels);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	form->addRow(buttons);
	connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	// A refused change reopens the dialog with every edit still in it.
	while (dialog.exec() == QDialog::Accepted) {
		s.mixScene = mixScene->currentText().trimmed().toStdString();
		s.gridShader = grid->text().trimmed().toStdString();
		s.distortShader = distort->text().trimmed().toStdString();
		s.channelCount = count->value();
		s.transitionMs = transition->value();
		s.blackoutMs = blackout->value();
		s.previewFps = fps->value();
		s.livePreviews = live->isChecked();
		s.snapshotsIncludeLevels = levels->isChecked();
		s.defaultFit = (FitMode)defaultFit->currentData().toInt();
		QString error;
		if (mixer_->setSettings(s, &error)) {
			return;
		}
		QMessageBox::warning(&dialog, "VJ Mixer settings", error + "\n\nNothing was changed yet.");
	}
}


// --- Library management ------------------------------------------------------

void MixerDock::selectLibrarySource(const std::string &uuid)
{
	if (selectedSource_ == uuid && selectedClip_.isEmpty()) {
		return;
	}
	selectedSource_ = uuid;
	selectedClip_.clear();
	repaintSelection();
}

void MixerDock::selectClip(const QString &path)
{
	ClipTile *tile = clipTile(path);
	if (!tile || selectedClip_ == path) {
		return;
	}
	selectedClip_ = path;
	// Remove, properties and filters act on its Clip source, if it has one.
	selectedSource_ = tile->sourceUuid();
	repaintSelection();
}

void MixerDock::repaintSelection()
{
	for (LibraryTile *tile : tiles()) {
		tile->update();
	}
	if (libraryPanel_) {
		for (ClipTile *tile : libraryPanel_->clipTiles) {
			tile->update();
		}
	}
	updateLibraryButtons();
}

void MixerDock::toggleSection(LibrarySection *section)
{
	section->setExpanded(!section->expanded());
	clips_->setCollapsed(section->key, !section->expanded());
	layoutLibrary(true);
	updatePreviewRequests();
	updateShowing();
}

void MixerDock::addClipFolder()
{
	const QString start = clips_->folders().isEmpty() ? QString() : clips_->folders().constLast();
	const QString folder = QFileDialog::getExistingDirectory(this, "Add clip folder", start);
	if (!folder.isEmpty()) {
		clips_->addFolder(folder);
	}
}

void MixerDock::analyseWithoutTempo(const QString &root, const QString &subfolder)
{
	QStringList paths;
	for (const ClipFile &file : clips_->files()) {
		const bool inside = root.isEmpty() ||
				    (file.root == root && (subfolder.isEmpty() || file.subfolder == subfolder ||
							   file.subfolder.startsWith(subfolder + "/")));
		if (inside && !file.analysed) {
			paths << file.path;
		}
	}
	if (paths.isEmpty()) {
		QMessageBox::information(this, "VJ Library", "Every clip here has a tempo (or was analysed without finding one).");
		return;
	}
	clips_->analyze(paths);
}

void MixerDock::showSectionMenu(LibrarySection *section, const QPoint &globalPos)
{
	QMenu menu;
	const bool clips = section->key == libraryGroupKey(LibraryGroup::Clips);
	const bool folder = !section->root.isEmpty();
	if (clips || folder) {
		int missing = 0;
		for (const ClipFile &file : clips_->files()) {
			const bool inside = clips || (file.root == section->root &&
						      (section->subfolder.isEmpty() || file.subfolder == section->subfolder ||
						       file.subfolder.startsWith(section->subfolder + "/")));
			missing += inside && !file.analysed ? 1 : 0;
		}
		const QString root = section->root, subfolder = section->subfolder;
		menu.addAction(QString("Analyse clips without a tempo (%1)").arg(missing), this,
			       [this, root, subfolder] { analyseWithoutTempo(root, subfolder); })
			->setEnabled(missing > 0);
	}
	if (clips) {
		menu.addAction("Add clip folder...", this, &MixerDock::addClipFolder);
		menu.addAction("Rescan clip folders", clips_, &ClipLibrary::rescan);
	}
	if (folder) {
		const QString path = section->subfolder.isEmpty() ? section->root : section->root + "/" + section->subfolder;
		menu.addAction("Open folder", this, [path] { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); });
		if (section->subfolder.isEmpty()) {
			const QString root = section->root;
			menu.addAction("Rescan", clips_, &ClipLibrary::rescan);
			menu.addSeparator();
			menu.addAction("Remove folder from the library", this, [this, root] { clips_->removeFolder(root); });
		}
	}
	if (menu.isEmpty()) {
		return;
	}
	execLibraryMenu(menu, globalPos);
}

void MixerDock::showClipMenu(const QString &path, const QPoint &globalPos)
{
	ClipTile *tile = clipTile(path);
	if (!tile) {
		return;
	}
	const std::string uuid = tile->sourceUuid();
	QMenu menu;
	QMenu *load = menu.addMenu("Load into");
	for (int ch : laneOrder_) {
		load->addAction(QString::fromStdString(channelSceneName(ch)), this, [this, ch, path] { loadClip(ch, path); });
	}
	load->setEnabled(!laneOrder_.empty());
	menu.addAction(clips_->file(path) && clips_->file(path)->analysed ? "Analyse again" : "Analyse tempo", this,
		       [this, path] { clips_->analyze({path}); })
		->setEnabled(!clips_->queuedForAnalysis(path));
	menu.addAction("Properties...", this, [this, path] {
		// Makes the Clip source first, so its mode and loop can be set
		// before it is loaded.
		OBSSource source = mixer_->clipSourceFor(path);
		if (!source) {
			source = mixer_->createClipSource(path);
		}
		if (source) {
			mixer_->openSourceProperties(obs_source_get_uuid(source));
		}
	});
	menu.addAction("Show in folder", this, [path] {
		QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
	});
	// By file, so the pad still works if the Clip source is removed or not made yet.
	addLoadMidiActions(&menu, "file:" + path.toStdString());
	menu.addAction("Filters...", this, [this, path] { openClipFilters(path); })
		->setToolTip("Filters added here apply whenever this clip plays, in any lane");
	menu.addAction("Re-label...", this, [this, path] {
		const ClipFile *clip = clips_->file(path);
		if (!clip) {
			return;
		}
		bool ok = false;
		const QString label = QInputDialog::getText(
			this, "Re-label clip",
			"Label (clips sort by label within their folder, e.g. \"01 Intro\"; empty restores \"" + clip->name +
				"\"):",
			QLineEdit::Normal, clip->label, &ok);
		if (ok) {
			clips_->setLabel(path, label);
		}
	});
	if (!uuid.empty()) {
		menu.addSeparator();
		menu.addAction("Remove Clip source from library...", this, [this, uuid] { removeFromLibrary(uuid); });
	}
	execLibraryMenu(menu, globalPos);
}

void MixerDock::updateLibraryButtons()
{
	LibraryPanel *lib = libraryPanel_;
	if (!lib) {
		return;
	}
	const bool selected = !selectedSource_.empty();
	lib->removeButton->setEnabled(selected);
	lib->propertiesButton->setEnabled(selected);
	lib->filtersButton->setEnabled(selected || !selectedClip_.isEmpty());
}

void MixerDock::populateAddMenu()
{
	LibraryPanel *lib = libraryPanel_;
	if (!lib) {
		return;
	}
	lib->addMenu->clear();
	lib->addMenu->addAction("Clip folder...", this, &MixerDock::addClipFolder);
	lib->addMenu->addSeparator();

	// New inputs, by type, as in OBS's Add Source menu.
	struct Type {
		QString name;
		std::string id;
	};
	std::vector<Type> types;
	const char *id = nullptr;
	const char *unversioned = nullptr;
	for (size_t i = 0; obs_enum_input_types2(i, &id, &unversioned); ++i) {
		const uint32_t caps = obs_get_source_output_flags(id);
		if ((caps & OBS_SOURCE_VIDEO) == 0 || (caps & (OBS_SOURCE_CAP_DISABLED | OBS_SOURCE_DEPRECATED)) != 0) {
			continue;
		}
		const char *display = obs_source_get_display_name(id);
		if (display) {
			types.push_back({QString::fromUtf8(display), id});
		}
	}
	std::sort(types.begin(), types.end(),
		  [](const Type &a, const Type &b) { return QString::localeAwareCompare(a.name, b.name) < 0; });
	QMenu *create = lib->addMenu->addMenu("New source");
	for (const Type &type : types) {
		const std::string typeId = type.id;
		const QString typeName = type.name;
		create->addAction(type.name, this, [this, typeId, typeName] {
			bool ok = false;
			const QString name = QInputDialog::getText(
				this, "New source", "Name:", QLineEdit::Normal,
				QString::fromStdString(ChannelManager::uniqueSourceName(typeName.toStdString())), &ok);
			if (!ok || name.trimmed().isEmpty()) {
				return;
			}
			OBSSource source = mixer_->createSource(typeId.c_str(), name.trimmed().toStdString());
			if (!source) {
				QMessageBox::warning(this, "VJ Mixer", "Could not create a \"" + typeName + "\" source.");
				return;
			}
			selectLibrarySource(obs_source_get_uuid(source));
		});
	}

	// Existing sources and scenes not in the library yet.
	QMenu *sourcesMenu = lib->addMenu->addMenu("Existing source");
	QMenu *scenesMenu = lib->addMenu->addMenu("Existing scene");
	for (const OBSSource &source : mixer_->addableSources()) {
		QMenu *menu = obs_scene_from_source(source) ? scenesMenu : sourcesMenu;
		const std::string uuid = obs_source_get_uuid(source);
		menu->addAction(QString::fromUtf8(obs_source_get_name(source)), this, [this, uuid] {
			OBSSourceAutoRelease s = obs_get_source_by_uuid(uuid.c_str());
			if (s) {
				mixer_->addToLibrary(s);
				selectLibrarySource(uuid);
			}
		});
	}
	sourcesMenu->setEnabled(!sourcesMenu->isEmpty());
	scenesMenu->setEnabled(!scenesMenu->isEmpty());
}

void MixerDock::removeFromLibrary(const std::string &uuid)
{
	OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
	if (!source) {
		return;
	}
	const QString name = QString::fromUtf8(obs_source_get_name(source));
	const ChannelManager::LibraryRemoval removal = mixer_->checkRemoval(uuid);
	if (!removal.loadedIn.empty()) {
		QStringList channels;
		for (int ch : removal.loadedIn) {
			channels << QString::fromStdString(channelSceneName(ch));
		}
		QMessageBox::information(this, "VJ Mixer",
					 QString("\"%1\" is loaded in %2. Load something else there first.")
						 .arg(name, channels.join(", ")));
		return;
	}
	const QString question =
		removal.deletesSource
			? QString("\"%1\" is not used in any other scene, so removing it from the library deletes "
				  "the source. Delete it?")
				  .arg(name)
			: QString("Remove \"%1\" from the library? It stays in the scenes that use it.").arg(name);
	if (QMessageBox::question(this, "Remove from library", question) != QMessageBox::Yes) {
		return;
	}
	source = nullptr; // do not keep it alive past the removal
	mixer_->removeFromLibrary(uuid);
}

void MixerDock::renameSource(const std::string &uuid)
{
	OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
	if (!source) {
		return;
	}
	bool ok = false;
	const QString name = QInputDialog::getText(this, "Rename source", "Name:", QLineEdit::Normal,
						   QString::fromUtf8(obs_source_get_name(source)), &ok);
	QString error;
	if (ok && !name.trimmed().isEmpty() && !mixer_->renameSource(uuid, name.trimmed().toStdString(), &error) &&
	    !error.isEmpty()) {
		QMessageBox::warning(this, "Rename source", error);
	}
}

void MixerDock::showLibraryMenu(const std::string &uuid, const QPoint &globalPos)
{
	QMenu menu;
	QMenu *load = menu.addMenu("Load into");
	for (int ch : laneOrder_) {
		load->addAction(QString::fromStdString(channelSceneName(ch)), this,
				[this, ch, uuid] { mixer_->load(ch, uuid); });
	}
	addLoadMidiActions(&menu, uuid);
	menu.addSeparator();
	menu.addAction("Rename...", this, [this, uuid] { renameSource(uuid); });
	menu.addAction("Properties...", this, [this, uuid] { mixer_->openSourceProperties(uuid); });
	menu.addAction("Filters...", this, [this, uuid] { mixer_->openSourceFiltersByUuid(uuid); });
	menu.addSeparator();
	menu.addAction("Remove from library...", this, [this, uuid] { removeFromLibrary(uuid); });
	execLibraryMenu(menu, globalPos);
}

void MixerDock::execLibraryMenu(QMenu &menu, const QPoint &globalPos)
{
	// The menu's tile or header is on the stack below exec's nested event
	// loop: no rebuild may delete it until the menu is done.
	++libraryMenus_;
	menu.exec(globalPos);
	--libraryMenus_;
	if (libraryMenus_ == 0 && libraryRebuildWaiting_) {
		libraryRebuildWaiting_ = false;
		rebuildLibrary(); // queued: after the tile's event handler returns
	}
}


// --- MIDI ----------------------------------------------------------------------

void MixerDock::addMidiActions(QMenu *menu, const std::vector<MidiHookTarget> &targets)
{
	for (const MidiHookTarget &t : targets) {
		const QString suffix = t.label.isEmpty() ? QString() : " (" + t.label + ")";
		const midi::Target target = t.target;
		menu->addAction("Learn MIDI" + suffix + "...", this, [this, target] { midi_->startLearn(target); });
		const QString bound = midi_->bindingLabel(target);
		if (!bound.isEmpty()) {
			menu->addAction("Forget MIDI" + suffix + ": " + bound, this, [this, target] { midi_->forget(target); });
		}
	}
}

void MixerDock::addLoadMidiActions(QMenu *menu, const std::string &sourceRef)
{
	QMenu *sub = menu->addMenu("MIDI pad: load into");
	for (int ch : laneOrder_) {
		const midi::Target target{midi::Param::LoadSource, ch, sourceRef, 0};
		const QString lane = QString::fromStdString(channelSceneName(ch));
		sub->addAction("Learn pad for " + lane + "...", this, [this, target] { midi_->startLearn(target); });
		const QString bound = midi_->bindingLabel(target);
		if (!bound.isEmpty()) {
			sub->addAction("Forget " + bound + " (" + lane + ")", this, [this, target] { midi_->forget(target); });
		}
	}
	sub->setEnabled(!laneOrder_.empty());
}

void MixerDock::attachMidi(QWidget *widget, std::vector<MidiHookTarget> targets, bool menu)
{
	MidiHook hook;
	hook.widget = widget;
	hook.baseTip = widget->toolTip();
	hook.targets = targets;
	// A small dot in the corner marks a control the controller drives.
	auto *dot = new QLabel("●", widget);
	dot->setStyleSheet("color: #2196F3; font-size: 7px; background: transparent;");
	dot->setAttribute(Qt::WA_TransparentForMouseEvents);
	dot->adjustSize();
	dot->move(0, 0);
	dot->hide();
	hook.dot = dot;
	if (menu) {
		widget->setContextMenuPolicy(Qt::CustomContextMenu);
		connect(widget, &QWidget::customContextMenuRequested, this, [this, widget, targets](const QPoint &pos) {
			QMenu m;
			addMidiActions(&m, targets);
			m.exec(widget->mapToGlobal(pos));
		});
	}
	midiHooks_.push_back(std::move(hook));
}

void MixerDock::refreshMidi()
{
	std::erase_if(midiHooks_, [](const MidiHook &h) { return h.widget.isNull(); });
	for (MidiHook &hook : midiHooks_) {
		QStringList bound;
		for (const MidiHookTarget &t : hook.targets) {
			const QString label = midi_->bindingLabel(t.target);
			if (!label.isEmpty()) {
				bound << (t.label.isEmpty() ? label : t.label + ": " + label);
			}
		}
		if (hook.dot) {
			hook.dot->setVisible(!bound.isEmpty());
			hook.dot->raise();
		}
		// Disabled controls keep the tooltip saying why.
		if (hook.widget->isEnabled()) {
			const QString midiTip = bound.isEmpty() ? "Right-click to learn MIDI" : "MIDI: " + bound.join(", ");
			hook.widget->setToolTip(hook.baseTip.isEmpty() ? midiTip : hook.baseTip + "\n" + midiTip);
		}
	}
	for (MixerLane *lane : lanes_) {
		lane->refreshMidi();
	}
	const int strips = midi_->stripCount();
	const int bankSize = midi::bankSize(midi_->config());
	bankBox_->setVisible(strips > 0 && mixer_->shownCount() > bankSize);
	const int first = midi_->bank() * bankSize + 1;
	bankLabel_->setText(QString("Bank %1 (CH %2-%3)").arg(midi_->bank() + 1).arg(first).arg(first + bankSize - 1));
}

void MixerDock::refreshMidiStatus()
{
	int open = 0;
	QStringList busy;
	for (const midi::PortStatus &port : midi_->ports()) {
		if (port.open) {
			++open;
		} else if (!port.error.empty()) {
			busy << QString::fromStdString(port.name);
		}
	}
	const QString profile = QString::fromStdString(midi_->config().profile.name);
	QString text = open > 0 ? QString("MIDI: %1 (%2 port%3)").arg(profile).arg(open).arg(open == 1 ? "" : "s")
				: QString("MIDI: no controller");
	if (!busy.isEmpty()) {
		text += " — busy: " + busy.join(", ");
	}
	midiStatus_->setText(text);
}

void MixerDock::openMidiDialog()
{
	showMidiDialog(midi_, mixer_, this);
}

} // namespace pm
