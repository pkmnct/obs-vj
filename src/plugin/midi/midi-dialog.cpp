#include "plugin/midi/midi-dialog.hpp"
#include "plugin/midi/midi-router.hpp"
#include "plugin/midi/midi-store.hpp"
#include "plugin/mixer/channel-manager.hpp"
#include "plugin/module-paths.hpp"

#include <obs-module.h>

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QTreeWidget>
#include <string_view>
#include <QVBoxLayout>

namespace pm {

using namespace midi;

namespace {

QPointer<QDialog> instance;

QString str(const std::string &s)
{
	return QString::fromStdString(s);
}

// Picks a target for a new mapping.
std::optional<Target> chooseTarget(QWidget *parent, ChannelManager *mixer)
{
	QDialog dialog(parent);
	dialog.setWindowTitle("New mapping");
	auto *form = new QFormLayout(&dialog);
	auto *param = new QComboBox;
	for (Param p : allParams()) {
		const ParamInfo &info = paramInfo(p);
		QString label = QString::fromUtf8(info.label);
		label[0] = label[0].toUpper();
		param->addItem((info.perChannel ? "Channel: " : "") + label, (int)p);
	}
	auto *channel = new QSpinBox;
	channel->setRange(1, kMaxChannels);
	auto *filter = new QComboBox;
	for (const MasterFilter &f : mixer->masterFilters()) {
		filter->addItem(str(f.name));
	}
	auto *snapshot = new QSpinBox;
	snapshot->setRange(1, 64);
	auto *source = new QComboBox;
	for (const OBSSource &s : mixer->librarySources()) {
		source->addItem(QString::fromUtf8(obs_source_get_name(s)), QString::fromUtf8(obs_source_get_uuid(s)));
	}
	form->addRow("Control", param);
	form->addRow("Channel", channel);
	form->addRow("Source to load", source);
	// A MilkDrop preset: which MilkDrop source plays which .milk file.
	auto *milkdrop = new QComboBox;
	obs_enum_sources(
		[](void *param, obs_source_t *s) {
			if (std::string_view(obs_source_get_unversioned_id(s)) == "pm_milkdrop_source") {
				auto *combo = static_cast<QComboBox *>(param);
				combo->addItem(QString::fromUtf8(obs_source_get_name(s)), QString::fromUtf8(obs_source_get_uuid(s)));
			}
			return true;
		},
		milkdrop);
	auto *presetFile = new QLineEdit;
	presetFile->setPlaceholderText("a .milk preset (right-click one in the MilkDrop Presets dock to pick from the browser)");
	auto *browse = new QPushButton("Browse...");
	auto *presetRow = new QHBoxLayout;
	presetRow->addWidget(presetFile, 1);
	presetRow->addWidget(browse);
	QObject::connect(browse, &QPushButton::clicked, &dialog, [&dialog, presetFile] {
		const QString file = QFileDialog::getOpenFileName(&dialog, "MilkDrop preset", presetFile->text(),
								  "MilkDrop presets (*.milk);;All files (*)");
		if (!file.isEmpty()) {
			presetFile->setText(QDir::toNativeSeparators(file));
		}
	});
	form->addRow("MilkDrop source", milkdrop);
	form->addRow("Preset file", presetRow);
	form->addRow("Master filter", filter);
	form->addRow("Snapshot", snapshot);
	auto update = [&] {
		const Param p = (Param)param->currentData().toInt();
		channel->setEnabled(paramInfo(p).perChannel);
		filter->setEnabled(p == Param::MasterFilterEnabled || p == Param::MasterFilterValue);
		snapshot->setEnabled(p == Param::RecallSnapshot);
		source->setEnabled(p == Param::LoadSource);
		milkdrop->setEnabled(p == Param::MilkdropPreset);
		presetFile->setEnabled(p == Param::MilkdropPreset);
		browse->setEnabled(p == Param::MilkdropPreset);
	};
	QObject::connect(param, &QComboBox::currentIndexChanged, &dialog, update);
	update();
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	buttons->button(QDialogButtonBox::Ok)->setText("Learn...");
	form->addRow(buttons);
	QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	if (dialog.exec() != QDialog::Accepted) {
		return std::nullopt;
	}
	Target t;
	t.param = (Param)param->currentData().toInt();
	if (paramInfo(t.param).perChannel) {
		t.channel = channel->value();
	}
	if (filter->isEnabled()) {
		if (filter->currentText().isEmpty()) {
			QMessageBox::information(parent, "New mapping", "The mix scene has no filters to bind.");
			return std::nullopt;
		}
		t.name = filter->currentText().toStdString();
	}
	if (t.param == Param::RecallSnapshot) {
		t.index = snapshot->value();
	}
	if (t.param == Param::LoadSource) {
		if (source->currentData().toString().isEmpty()) {
			QMessageBox::information(parent, "New mapping",
						 "The library has no sources to load. Add one, or right-click a clip in the library "
						 "and learn MIDI there.");
			return std::nullopt;
		}
		t.name = source->currentData().toString().toStdString();
	}
	if (t.param == Param::MilkdropPreset) {
		if (milkdrop->currentData().toString().isEmpty() || presetFile->text().trimmed().isEmpty()) {
			QMessageBox::information(parent, "New mapping",
						 "Pick a MilkDrop source and a preset file (the source must already exist).");
			return std::nullopt;
		}
		t.name = milkdropRef(milkdrop->currentData().toString().toStdString(),
				     QDir::toNativeSeparators(presetFile->text().trimmed()).toStdString());
	}
	return t;
}

class MidiDialog : public QDialog {
public:
	MidiDialog(MidiRouter *midi, ChannelManager *mixer, QWidget *parent) : QDialog(parent), midi_(midi), mixer_(mixer)
	{
		setWindowTitle("VJ Mixer MIDI");
		resize(820, 560);
		auto *root = new QVBoxLayout(this);
		auto *tabs = new QTabWidget;
		root->addWidget(tabs);
		tabs->addTab(buildController(), "Controller");
		tabs->addTab(buildStrips(), "Strips");
		tabs->addTab(buildMappings(), "Mappings");
		tabs->addTab(buildMonitor(), "Monitor");
		auto *close = new QDialogButtonBox(QDialogButtonBox::Close);
		connect(close, &QDialogButtonBox::rejected, this, &QDialog::close);
		root->addWidget(close);

		// Deferred: the change may come from a widget in the tables, which a
		// refresh replaces; it must not be deleted inside its own signal.
		connect(midi_, &MidiRouter::configChanged, this, [this] {
			if (refreshQueued_) {
				return;
			}
			refreshQueued_ = true;
			QTimer::singleShot(0, this, [this] {
				refreshQueued_ = false;
				refreshProfiles();
				refreshStrips();
				refreshMappings();
				refreshPorts();
			});
		});
		connect(midi_, &MidiRouter::portsChanged, this, [this] { refreshPorts(); });
		connect(midi_, &MidiRouter::monitorChanged, this, [this] { refreshMonitor(); });
		// Activity lights fade on their own.
		auto *activity = new QTimer(this);
		activity->setInterval(250);
		connect(activity, &QTimer::timeout, this, [this] { refreshActivity(); });
		activity->start();

		refreshProfiles();
		refreshPorts();
		refreshStrips();
		refreshMappings();
		refreshMonitor();
	}

private:
	// --- Controller tab -------------------------------------------------------

	QWidget *buildController()
	{
		auto *page = new QWidget;
		auto *layout = new QVBoxLayout(page);
		auto *profileRow = new QHBoxLayout;
		profileRow->addWidget(new QLabel("Controller profile:"));
		profile_ = new QComboBox;
		profileRow->addWidget(profile_, 1);
		auto *importProfile = new QPushButton("Load profile...");
		auto *exportProfile = new QPushButton("Save profile...");
		importProfile->setToolTip("Load a profile file (JSON) someone shared; it is kept with your profiles");
		exportProfile->setToolTip("Save the current profile to share it");
		profileRow->addWidget(importProfile);
		profileRow->addWidget(exportProfile);
		layout->addLayout(profileRow);

		profileInfo_ = new QLabel;
		profileInfo_->setWordWrap(true);
		profileInfo_->setEnabled(false);
		layout->addWidget(profileInfo_);

		auto *portsRow = new QHBoxLayout;
		portsRow->addWidget(new QLabel("Input ports:"));
		portsRow->addStretch();
		autoPorts_ = new QPushButton("Use the profile's ports");
		autoPorts_->setToolTip("Open every port whose name matches the profile, instead of a chosen list");
		portsRow->addWidget(autoPorts_);
		layout->addLayout(portsRow);
		ports_ = new QTreeWidget;
		ports_->setHeaderLabels({"Port", "Status", ""});
		ports_->setRootIsDecorated(false);
		ports_->header()->setStretchLastSection(false);
		ports_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
		layout->addWidget(ports_, 1);
		backend_ = new QLabel;
		backend_->setEnabled(false);
		layout->addWidget(backend_);

		connect(profile_, &QComboBox::activated, this, [this](int index) {
			const auto files = midi_->profiles();
			if (index >= 0 && index < (int)files.size()) {
				midi_->setProfile(files[(size_t)index].profile);
			}
		});
		connect(importProfile, &QPushButton::clicked, this, [this] {
			const QString file = QFileDialog::getOpenFileName(this, "Load controller profile", QString(),
									  "Profiles (*.json)");
			if (file.isEmpty()) {
				return;
			}
			QString error;
			if (auto p = midi_->importProfile(file, &error)) {
				midi_->setProfile(*p);
			} else {
				QMessageBox::warning(this, "Load profile", error);
			}
		});
		connect(exportProfile, &QPushButton::clicked, this, [this] {
			const Profile &p = midi_->config().profile;
			QString name = str(p.name).toLower().replace(' ', '-');
			const QString file = QFileDialog::getSaveFileName(this, "Save controller profile", name + ".json",
									  "Profiles (*.json)");
			QString error;
			if (!file.isEmpty() && !midi_->exportProfile(p, file, &error)) {
				QMessageBox::warning(this, "Save profile", error);
			}
		});
		connect(autoPorts_, &QPushButton::clicked, this, [this] {
			MidiConfig c = midi_->config();
			c.ports.clear();
			midi_->setConfig(c);
		});
		connect(ports_, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item, int column) {
			if (column != 0 || refreshingPorts_) {
				return;
			}
			// Choosing ports by hand switches to an explicit list.
			MidiConfig c = midi_->config();
			std::vector<std::string> chosen;
			for (int i = 0; i < ports_->topLevelItemCount(); ++i) {
				QTreeWidgetItem *it = ports_->topLevelItem(i);
				if (it->checkState(0) == Qt::Checked) {
					chosen.push_back(it->text(0).toStdString());
				}
			}
			c.ports = chosen;
			midi_->setConfig(c);
			(void)item;
		});
		return page;
	}

	void refreshProfiles()
	{
		QSignalBlocker block(profile_);
		profile_->clear();
		const Profile &current = midi_->config().profile;
		int selected = -1;
		const auto files = midi_->profiles();
		for (size_t i = 0; i < files.size(); ++i) {
			profile_->addItem(str(files[i].profile.name) + (files[i].builtIn ? "" : "  (your profile)"));
			if (files[i].profile.name == current.name && selected < 0) {
				selected = (int)i;
			}
		}
		if (selected < 0) {
			profile_->addItem(str(current.name) + "  (custom)");
			selected = profile_->count() - 1;
		}
		profile_->setCurrentIndex(selected);
		profileInfo_->setText(
			QString("%1 controls, %2 strips. Matches ports containing \"%3\".")
				.arg(current.controls.size())
				.arg(current.strips.size())
				.arg(current.portMatch.empty() ? QString("(nothing: choose ports below)") : str(current.portMatch)));
	}

	void refreshPorts()
	{
		refreshingPorts_ = true;
		ports_->clear();
		const MidiConfig &c = midi_->config();
		for (const PortStatus &p : midi_->ports()) {
			auto *item = new QTreeWidgetItem(ports_);
			item->setText(0, str(p.name));
			item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
			item->setCheckState(0, portWanted(c, p.name) ? Qt::Checked : Qt::Unchecked);
			item->setText(1, p.open ? "open" : !p.error.empty() ? "busy: " + str(p.error) : "not used");
		}
		autoPorts_->setEnabled(!c.ports.empty());
		backend_->setText("MIDI backend: " + midi_->backendName());
		refreshingPorts_ = false;
		refreshActivity();
	}

	void refreshActivity()
	{
		for (int i = 0; i < ports_->topLevelItemCount(); ++i) {
			QTreeWidgetItem *item = ports_->topLevelItem(i);
			item->setText(2, midi_->recentlyActive(item->text(0).toStdString()) ? "●" : "");
			item->setForeground(2, QColor(76, 175, 80));
		}
	}

	// --- Strips tab ---------------------------------------------------------

	QWidget *buildStrips()
	{
		auto *page = new QWidget;
		auto *layout = new QVBoxLayout(page);
		auto *intro = new QLabel("A strip is a group of controls (a fader and a knob) that drives whichever "
					 "channel it is linked to. Change a link here or from the strip picker in a "
					 "lane's header. Banks shift every strip by the bank size, so six strips can "
					 "reach CH 7-12.");
		intro->setWordWrap(true);
		layout->addWidget(intro);
		strips_ = new QTableWidget(0, 3);
		strips_->setHorizontalHeaderLabels({"Strip", "Controls", "Linked channel (bank 1)"});
		strips_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
		strips_->verticalHeader()->hide();
		layout->addWidget(strips_, 1);
		auto *bankRow = new QHBoxLayout;
		bankRow->addWidget(new QLabel("Bank size:"));
		bankSize_ = new QSpinBox;
		bankSize_->setRange(0, kMaxChannels);
		bankSize_->setSpecialValueText("number of strips");
		bankRow->addWidget(bankSize_);
		bankRow->addStretch();
		layout->addLayout(bankRow);
		connect(bankSize_, &QSpinBox::valueChanged, this, [this](int size) {
			MidiConfig c = midi_->config();
			if (c.profile.bankSize != size) {
				c.profile.bankSize = size;
				midi_->setConfig(c);
			}
		});
		return page;
	}

	void refreshStrips()
	{
		const MidiConfig &c = midi_->config();
		{
			QSignalBlocker block(bankSize_);
			bankSize_->setValue(c.profile.bankSize);
		}
		strips_->setRowCount((int)c.profile.strips.size());
		for (size_t s = 0; s < c.profile.strips.size(); ++s) {
			const Strip &strip = c.profile.strips[s];
			QStringList controls;
			for (const StripControl &sc : strip.controls) {
				controls << str(sc.control) + " → " + QString::fromUtf8(paramInfo(sc.role).label);
			}
			auto *name = new QTableWidgetItem(str(strip.name));
			name->setFlags(name->flags() & ~Qt::ItemIsEditable);
			auto *list = new QTableWidgetItem(controls.join(", "));
			list->setFlags(list->flags() & ~Qt::ItemIsEditable);
			strips_->setItem((int)s, 0, name);
			strips_->setItem((int)s, 1, list);
			auto *link = new QSpinBox;
			link->setRange(0, kMaxChannels);
			link->setSpecialValueText("none");
			link->setPrefix("CH ");
			link->setValue(stripLink(c, s));
			const size_t index = s;
			connect(link, &QSpinBox::valueChanged, this, [this, index](int channel) {
				MidiConfig cfg = midi_->config();
				while (cfg.stripLinks.size() <= index) {
					cfg.stripLinks.push_back((int)cfg.stripLinks.size() + 1);
				}
				cfg.stripLinks[index] = channel;
				midi_->setConfig(cfg);
			});
			strips_->setCellWidget((int)s, 2, link);
		}
		if (c.profile.strips.empty()) {
			strips_->setRowCount(1);
			auto *none = new QTableWidgetItem("This profile has no strips. Use MIDI learn, or a profile with strips.");
			none->setFlags(Qt::NoItemFlags);
			strips_->setItem(0, 1, none);
		}
	}

	// --- Mappings tab ---------------------------------------------------------

	QWidget *buildMappings()
	{
		auto *page = new QWidget;
		auto *layout = new QVBoxLayout(page);
		auto *intro = new QLabel("Direct mappings, made by MIDI learn (right-click any mixer control) or here. "
					 "They override strip roles on the same control.");
		intro->setWordWrap(true);
		layout->addWidget(intro);
		mappings_ = new QTableWidget(0, 6);
		mappings_->setHorizontalHeaderLabels({"Control", "Drives", "Button mode", "Invert", "Pick up", ""});
		mappings_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
		mappings_->verticalHeader()->hide();
		layout->addWidget(mappings_, 1);
		auto *buttons = new QHBoxLayout;
		auto *add = new QPushButton("Add mapping...");
		auto *import = new QPushButton("Import from obs-midi-mg...");
		import->setToolTip("Turn obs-midi-mg bindings on channel scenes, \"N - \" sources and the mix scene's "
				   "filters into mappings here");
		buttons->addWidget(add);
		buttons->addWidget(import);
		buttons->addStretch();
		layout->addLayout(buttons);
		connect(add, &QPushButton::clicked, this, [this] {
			if (auto target = chooseTarget(this, mixer_)) {
				midi_->startLearn(*target);
				QMessageBox::information(this, "Learn MIDI",
							 "Move a control on your controller, then close this message.");
				midi_->cancelLearn(); // if nothing was moved
			}
		});
		connect(import, &QPushButton::clicked, this, [this] { importObsMidiMgFile(); });
		return page;
	}

	void refreshMappings()
	{
		const MidiConfig &c = midi_->config();
		mappings_->setRowCount((int)c.bindings.size());
		for (size_t i = 0; i < c.bindings.size(); ++i) {
			const Binding &b = c.bindings[i];
			const int row = (int)i;
			auto *control = new QTableWidgetItem(midi_->addressLabel(b.address));
			control->setFlags(control->flags() & ~Qt::ItemIsEditable);
			auto *target = new QTableWidgetItem(str(describe(b.target)));
			target->setFlags(target->flags() & ~Qt::ItemIsEditable);
			mappings_->setItem(row, 0, control);
			mappings_->setItem(row, 1, target);

			auto edit = [this, row](auto change) {
				MidiConfig cfg = midi_->config();
				if (row < (int)cfg.bindings.size()) {
					change(cfg.bindings[(size_t)row]);
					midi_->setConfig(cfg);
				}
			};
			if (b.kind == ControlKind::Button) {
				auto *mode = new QComboBox;
				mode->addItem("toggle", (int)ButtonMode::Toggle);
				mode->addItem("momentary (held)", (int)ButtonMode::Momentary);
				mode->addItem("trigger", (int)ButtonMode::Trigger);
				mode->setCurrentIndex(mode->findData((int)b.response.buttonMode));
				connect(mode, &QComboBox::activated, this, [edit, mode](int index) {
					edit([&](Binding &x) { x.response.buttonMode = (ButtonMode)mode->itemData(index).toInt(); });
				});
				mappings_->setCellWidget(row, 2, mode);
			} else {
				auto *kind = new QTableWidgetItem(b.kind == ControlKind::Relative ? "encoder" : "fader / knob");
				kind->setFlags(kind->flags() & ~Qt::ItemIsEditable);
				mappings_->setItem(row, 2, kind);
				mappings_->removeCellWidget(row, 2);
			}
			auto *invert = new QCheckBox;
			invert->setChecked(b.response.invert);
			connect(invert, &QCheckBox::toggled, this,
				[edit](bool on) { edit([&](Binding &x) { x.response.invert = on; }); });
			mappings_->setCellWidget(row, 3, invert);
			auto *soft = new QCheckBox;
			soft->setChecked(b.response.softTakeover);
			soft->setEnabled(b.kind == ControlKind::Absolute);
			soft->setToolTip("Soft takeover: after the value changes elsewhere, wait until the control reaches it");
			connect(soft, &QCheckBox::toggled, this,
				[edit](bool on) { edit([&](Binding &x) { x.response.softTakeover = on; }); });
			mappings_->setCellWidget(row, 4, soft);
			auto *remove = new QPushButton("Remove");
			connect(remove, &QPushButton::clicked, this, [this, row] {
				MidiConfig cfg = midi_->config();
				if (row < (int)cfg.bindings.size()) {
					cfg.bindings.erase(cfg.bindings.begin() + row);
					midi_->setConfig(cfg);
				}
			});
			mappings_->setCellWidget(row, 5, remove);
		}
		mappings_->resizeColumnToContents(0);
	}

	void importObsMidiMgFile()
	{
		// obs-midi-mg keeps its config next to ours under plugin_config.
		QDir dir(moduleConfigPath(""));
		dir.cdUp();
		const QString guess = dir.filePath("obs-midi-mg/obs-midi-mg-config.json");
		const QString file = QFileDialog::getOpenFileName(this, "Import obs-midi-mg bindings",
								  QFileInfo::exists(guess) ? guess : QString(),
								  "obs-midi-mg config (*.json)");
		if (file.isEmpty()) {
			return;
		}
		obs_data_t *mmg = obs_data_create_from_json_file(file.toUtf8().constData());
		ImportResult result = importObsMidiMg(mmg, mixer_->state().settings.mixScene);
		obs_data_release(mmg);

		MidiConfig c = midi_->config();
		for (const Binding &b : result.bindings) {
			bind(c, b);
		}
		midi_->setConfig(c);

		QString text = QString("Imported %1 mapping(s).").arg(result.bindings.size());
		if (!result.bindings.empty()) {
			text += "\n\nobs-midi-mg still acts on these controls. In Tools > obs-midi-mg Setup, disable "
				"those bindings (or remove obs-midi-mg) so nothing acts twice.";
		}
		if (!result.notes.empty()) {
			QStringList notes;
			for (const std::string &n : result.notes) {
				notes << "• " + str(n);
			}
			text += "\n\nNot imported:\n" + notes.join("\n");
		}
		QMessageBox::information(this, "Import from obs-midi-mg", text);
	}

	// --- Monitor tab --------------------------------------------------------

	QWidget *buildMonitor()
	{
		auto *page = new QWidget;
		auto *layout = new QVBoxLayout(page);
		auto *intro = new QLabel("Every message from open ports, and what it did. Move a control to see what "
					 "it sends.");
		intro->setWordWrap(true);
		layout->addWidget(intro);
		monitor_ = new QListWidget;
		monitor_->setUniformItemSizes(true);
		layout->addWidget(monitor_, 1);
		return page;
	}

	void refreshMonitor()
	{
		const QStringList &lines = midi_->monitor();
		const bool atEnd = monitor_->count() == 0 ||
				   monitor_->currentRow() < 0 ||
				   monitor_->currentRow() == monitor_->count() - 1;
		monitor_->clear();
		monitor_->addItems(lines);
		if (atEnd && monitor_->count() > 0) {
			monitor_->setCurrentRow(monitor_->count() - 1);
		}
	}

	MidiRouter *midi_;
	ChannelManager *mixer_;
	QComboBox *profile_ = nullptr;
	QLabel *profileInfo_ = nullptr;
	QPushButton *autoPorts_ = nullptr;
	QTreeWidget *ports_ = nullptr;
	QLabel *backend_ = nullptr;
	bool refreshingPorts_ = false;
	bool refreshQueued_ = false;
	QTableWidget *strips_ = nullptr;
	QSpinBox *bankSize_ = nullptr;
	QTableWidget *mappings_ = nullptr;
	QListWidget *monitor_ = nullptr;
};

} // namespace

void showMidiDialog(MidiRouter *midi, ChannelManager *mixer, QWidget *parent)
{
	if (!instance) {
		instance = new MidiDialog(midi, mixer, parent ? parent->window() : nullptr);
		instance->setAttribute(Qt::WA_DeleteOnClose);
	}
	instance->show();
	instance->raise();
	instance->activateWindow();
}

} // namespace pm
