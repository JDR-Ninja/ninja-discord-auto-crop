/*
Ninja Discord Auto Crop — native OBS dock

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#include "plugin-dock.hpp"
#include "discord-analysis-manager.hpp"
#include "obs-raii.hpp"
#include "participant-source.hpp"
#include "plugin-config.hpp"
#include "plugin-support.h"
#include "tile-detector.hpp"

#include <obs-module.h>

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <vector>

namespace dac {

namespace {

QString Tr(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

struct SourceEntry {
	QString name;
	bool isScene = false;
};

bool CollectSource(void *param, obs_source_t *source)
{
	auto *entries = static_cast<std::vector<SourceEntry> *>(param);

	if (AnalysisManager::IsCompatibleInput(source)) {
		const char *name = obs_source_get_name(source);
		if (name && *name)
			entries->push_back({QString::fromUtf8(name), obs_source_is_scene(source)});
	}

	return true;
}

/* obs_enum_sources() returns creation order; sort inputs before scenes, alphabetical. */
void SortSourceEntries(std::vector<SourceEntry> &entries)
{
	std::sort(entries.begin(), entries.end(), [](const SourceEntry &a, const SourceEntry &b) {
		if (a.isScene != b.isScene)
			return !a.isScene;
		return QString::localeAwareCompare(a.name, b.name) < 0;
	});
}

} // namespace

/* Qt UI thread. Plain QWidget without signals, so no Q_OBJECT. */
class DebugPreview : public QWidget {
public:
	explicit DebugPreview(QWidget *parent = nullptr) : QWidget(parent)
	{
		setMinimumHeight(150);
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
	}

	void SetSnapshot(QImage image, std::vector<DetectedTile> tiles, std::vector<NormalizedRect> rejected)
	{
		image_ = std::move(image);
		tiles_ = std::move(tiles);
		rejected_ = std::move(rejected);
		update();
	}

	void Clear()
	{
		image_ = QImage();
		tiles_.clear();
		rejected_.clear();
		update();
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter painter(this);
		painter.fillRect(rect(), QColor(24, 24, 28));

		if (image_.isNull()) {
			painter.setPen(QColor(150, 150, 150));
			painter.drawText(rect(), Qt::AlignCenter, Tr("Dock.Debug.NoPreview"));
			return;
		}

		const QSize scaled = image_.size().scaled(size(), Qt::KeepAspectRatio);
		const QRect target(QPoint((width() - scaled.width()) / 2, (height() - scaled.height()) / 2), scaled);
		painter.drawImage(target, image_);

		const auto toWidget = [&target](const NormalizedRect &r) {
			return QRectF(target.x() + r.x * target.width(), target.y() + r.y * target.height(),
				      r.width * target.width(), r.height * target.height());
		};

		painter.setPen(QPen(QColor(200, 80, 80, 180), 1, Qt::DashLine));
		for (const NormalizedRect &r : rejected_)
			painter.drawRect(toWidget(r));

		painter.setPen(QPen(QColor(80, 220, 120), 2));
		QFont font = painter.font();
		font.setPointSizeF(8.0);
		painter.setFont(font);

		for (size_t i = 0; i < tiles_.size(); ++i) {
			const DetectedTile &tile = tiles_[i];
			const QRectF box = toWidget(tile.rect);
			painter.drawRect(box);

			const QString label = QStringLiteral("%1  r%2c%3  %4")
						      .arg(i + 1)
						      .arg(tile.row)
						      .arg(tile.column)
						      .arg(static_cast<double>(tile.confidence), 0, 'f', 2);

			painter.fillRect(QRectF(box.x(), box.y(), std::min(box.width(), 92.0), 13.0),
					 QColor(0, 0, 0, 170));
			painter.drawText(QPointF(box.x() + 3.0, box.y() + 10.0), label);
		}
	}

private:
	QImage image_;
	std::vector<DetectedTile> tiles_;
	std::vector<NormalizedRect> rejected_;
};

SplitterDock::SplitterDock(QWidget *parent) : QWidget(parent)
{
	BuildUi();
	ConnectSignals();
	ReloadFromManager();

	refreshTimer_ = new QTimer(this);
	refreshTimer_->setInterval(250);
	connect(refreshTimer_, &QTimer::timeout, this, &SplitterDock::RefreshStatus);
	refreshTimer_->start();
}

SplitterDock::~SplitterDock() = default;

void SplitterDock::BuildUi()
{
	setMinimumWidth(280);

	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(0, 0, 0, 0);

	auto *tabs = new QTabWidget(this);
	tabs->setDocumentMode(true);
	root->addWidget(tabs);

	/* Per-page scroll areas keep the dock's minimum height small. */
	auto *generalScroll = new QScrollArea(tabs);
	generalScroll->setWidgetResizable(true);
	generalScroll->setFrameShape(QFrame::NoFrame);
	auto *generalContent = new QWidget(generalScroll);
	generalScroll->setWidget(generalContent);
	auto *generalLayout = new QVBoxLayout(generalContent);
	generalLayout->setContentsMargins(8, 8, 8, 8);
	generalLayout->setSpacing(8);
	tabs->addTab(generalScroll, Tr("Dock.Tab.General"));

	auto *inputGroup = new QGroupBox(Tr("Dock.Group.Input"), generalContent);
	auto *inputLayout = new QVBoxLayout(inputGroup);

	auto *inputRow = new QHBoxLayout();
	inputCombo_ = new QComboBox(inputGroup);
	inputCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
	refreshSourcesButton_ = new QPushButton(Tr("Dock.Refresh"), inputGroup);
	refreshSourcesButton_->setMaximumWidth(90);
	inputRow->addWidget(inputCombo_, 1);
	inputRow->addWidget(refreshSourcesButton_);
	inputLayout->addLayout(inputRow);
	analyzeButton_ = new QPushButton(Tr("Dock.AnalyzeNow"), inputGroup);
	inputLayout->addWidget(analyzeButton_);

	generalLayout->addWidget(inputGroup);

	auto *statusGroup = new QGroupBox(Tr("Dock.Group.Status"), generalContent);
	auto *statusForm = new QFormLayout(statusGroup);

	stateLabel_ = new QLabel(QStringLiteral("-"), statusGroup);
	messageLabel_ = new QLabel(QStringLiteral("-"), statusGroup);
	messageLabel_->setWordWrap(true);
	countdownLabel_ = new QLabel(QStringLiteral("-"), statusGroup);
	tilesLabel_ = new QLabel(QStringLiteral("-"), statusGroup);
	confidenceLabel_ = new QLabel(QStringLiteral("-"), statusGroup);
	resolutionLabel_ = new QLabel(QStringLiteral("-"), statusGroup);
	revisionLabel_ = new QLabel(QStringLiteral("-"), statusGroup);

	statusForm->addRow(Tr("Dock.Status.State"), stateLabel_);
	statusForm->addRow(Tr("Dock.Status.Message"), messageLabel_);
	statusForm->addRow(Tr("Dock.Status.NextAnalysis"), countdownLabel_);
	statusForm->addRow(Tr("Dock.Status.Tiles"), tilesLabel_);
	statusForm->addRow(Tr("Dock.Status.Confidence"), confidenceLabel_);
	statusForm->addRow(Tr("Dock.Status.Resolution"), resolutionLabel_);
	statusForm->addRow(Tr("Dock.Status.Revision"), revisionLabel_);

	generalLayout->addWidget(statusGroup);
	generalLayout->addStretch(1);

	auto *participantsScroll = new QScrollArea(tabs);
	participantsScroll->setWidgetResizable(true);
	participantsScroll->setFrameShape(QFrame::NoFrame);
	auto *participantsContent = new QWidget(participantsScroll);
	participantsScroll->setWidget(participantsContent);
	auto *participantsLayout = new QVBoxLayout(participantsContent);
	participantsLayout->setContentsMargins(8, 8, 8, 8);
	participantsLayout->setSpacing(8);
	tabs->addTab(participantsScroll, Tr("Dock.Tab.Participants"));

	auto *sourceGroup = new QGroupBox(Tr("Dock.Group.ParticipantSources"), participantsContent);
	auto *sourceLayout = new QVBoxLayout(sourceGroup);
	auto *sourceCountForm = new QFormLayout();
	maxSourcesSpin_ = new QSpinBox(sourceGroup);
	maxSourcesSpin_->setRange(kMinParticipantSlots, kMaxParticipantSlots);
	sourceCountForm->addRow(Tr("Dock.MaxSources"), maxSourcesSpin_);
	sourceLayout->addLayout(sourceCountForm);

	createButton_ = new QPushButton(Tr("Dock.CreateSources"), sourceGroup);
	addToSceneButton_ = new QPushButton(Tr("Dock.AddToScene"), sourceGroup);
	removeButton_ = new QPushButton(Tr("Dock.RemoveSources"), sourceGroup);
	createButton_->setToolTip(Tr("Dock.CreateSources.Tip"));
	addToSceneButton_->setToolTip(Tr("Dock.AddToScene.Tip"));
	sourceLayout->addWidget(createButton_);
	sourceLayout->addWidget(addToSceneButton_);
	sourceLayout->addWidget(removeButton_);
	participantsLayout->addWidget(sourceGroup);

	auto *slotGroup = new QGroupBox(Tr("Dock.Group.Slots"), participantsContent);
	auto *slotLayout = new QVBoxLayout(slotGroup);
	slotList_ = new QListWidget(slotGroup);
	slotList_->setSelectionMode(QAbstractItemView::SingleSelection);
	slotList_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	slotList_->setMinimumHeight(170);
	slotLayout->addWidget(slotList_);

	captureReferencesButton_ = new QPushButton(Tr("Dock.Tracking.CaptureAll"), slotGroup);
	captureReferencesButton_->setToolTip(Tr("Dock.Tracking.CaptureAll.Tip"));
	slotLayout->addWidget(captureReferencesButton_);

	auto *labelRow = new QHBoxLayout();
	slotLabelEdit_ = new QLineEdit(slotGroup);
	slotLabelEdit_->setPlaceholderText(Tr("Dock.Tracking.Label.Placeholder"));
	saveLabelButton_ = new QPushButton(Tr("Dock.Tracking.SaveLabel"), slotGroup);
	labelRow->addWidget(slotLabelEdit_, 1);
	labelRow->addWidget(saveLabelButton_);
	slotLayout->addLayout(labelRow);

	auto *assignmentRow = new QHBoxLayout();
	detectedTileSpin_ = new QSpinBox(slotGroup);
	detectedTileSpin_->setRange(1, kMaxParticipantSlots);
	detectedTileSpin_->setPrefix(Tr("Dock.Tracking.DetectedTilePrefix"));
	assignReferenceButton_ = new QPushButton(Tr("Dock.Tracking.Assign"), slotGroup);
	assignmentRow->addWidget(detectedTileSpin_);
	assignmentRow->addWidget(assignReferenceButton_, 1);
	slotLayout->addLayout(assignmentRow);

	clearReferenceButton_ = new QPushButton(Tr("Dock.Tracking.Clear"), slotGroup);
	slotLayout->addWidget(clearReferenceButton_);
	participantsLayout->addWidget(slotGroup);

	auto *previewGroup = new QGroupBox(Tr("Dock.Group.Preview"), participantsContent);
	auto *previewLayout = new QVBoxLayout(previewGroup);
	debugCheck_ = new QCheckBox(Tr("Dock.Debug"), previewGroup);
	previewLayout->addWidget(debugCheck_);
	preview_ = new DebugPreview(previewGroup);
	previewLayout->addWidget(preview_);
	participantsLayout->addWidget(previewGroup);
	participantsLayout->addStretch(1);

	auto *analysisScroll = new QScrollArea(tabs);
	analysisScroll->setWidgetResizable(true);
	analysisScroll->setFrameShape(QFrame::NoFrame);
	auto *analysisContent = new QWidget(analysisScroll);
	analysisScroll->setWidget(analysisContent);
	auto *analysisLayout = new QVBoxLayout(analysisContent);
	analysisLayout->setContentsMargins(8, 8, 8, 8);
	analysisLayout->setSpacing(8);
	tabs->addTab(analysisScroll, Tr("Dock.Tab.Analysis"));

	auto *settingsGroup = new QGroupBox(Tr("Dock.Group.Analysis"), analysisContent);
	auto *form = new QFormLayout(settingsGroup);

	modeCombo_ = new QComboBox(settingsGroup);
	modeCombo_->addItem(Tr("Dock.Mode.Automatic"), QStringLiteral("automatic"));
	modeCombo_->addItem(Tr("Dock.Mode.Manual"), QStringLiteral("manual"));
	form->addRow(Tr("Dock.Mode"), modeCombo_);

	intervalSpin_ = new QSpinBox(settingsGroup);
	intervalSpin_->setRange(kMinIntervalSeconds, kMaxIntervalSeconds);
	intervalSpin_->setSuffix(QStringLiteral(" s"));
	form->addRow(Tr("Dock.Interval"), intervalSpin_);

	confirmationsSpin_ = new QSpinBox(settingsGroup);
	confirmationsSpin_->setRange(kMinConfirmations, kMaxConfirmations);
	form->addRow(Tr("Dock.Confirmations"), confirmationsSpin_);

	disappearanceSpin_ = new QSpinBox(settingsGroup);
	disappearanceSpin_->setRange(kMinDisappearanceSeconds, kMaxDisappearanceSeconds);
	disappearanceSpin_->setSuffix(QStringLiteral(" s"));
	form->addRow(Tr("Dock.Disappearance"), disappearanceSpin_);

	confidenceSpin_ = new QDoubleSpinBox(settingsGroup);
	confidenceSpin_->setRange(0.0, 1.0);
	confidenceSpin_->setSingleStep(0.05);
	confidenceSpin_->setDecimals(2);
	form->addRow(Tr("Dock.MinConfidence"), confidenceSpin_);

	analysisWidthSpin_ = new QSpinBox(settingsGroup);
	analysisWidthSpin_->setRange(kMinAnalysisWidth, kMaxAnalysisWidth);
	analysisWidthSpin_->setSingleStep(20);
	analysisWidthSpin_->setSuffix(QStringLiteral(" px"));
	form->addRow(Tr("Dock.AnalysisWidth"), analysisWidthSpin_);

	analysisLayout->addWidget(settingsGroup);
	analysisLayout->addStretch(1);
}

void SplitterDock::ConnectSignals()
{
	connect(refreshSourcesButton_, &QPushButton::clicked, this, [this] { RefreshSourceList(); });

	connect(inputCombo_, &QComboBox::currentIndexChanged, this, [this](int index) {
		if (updating_ || index < 0)
			return;

		AnalysisManager *manager = AnalysisManager::Instance();
		if (!manager)
			return;

		const QString name = inputCombo_->itemData(index).toString();
		if (name.isEmpty())
			manager->SetInputSource(nullptr);
		else
			manager->SetInputSourceByName(name.toUtf8().constData());

		PushSettingsToManager();
	});

	const auto onChanged = [this] {
		if (!updating_)
			PushSettingsToManager();
	};

	connect(modeCombo_, &QComboBox::currentIndexChanged, this, [onChanged](int) { onChanged(); });
	connect(intervalSpin_, &QSpinBox::valueChanged, this, [onChanged](int) { onChanged(); });
	connect(confirmationsSpin_, &QSpinBox::valueChanged, this, [onChanged](int) { onChanged(); });
	connect(disappearanceSpin_, &QSpinBox::valueChanged, this, [onChanged](int) { onChanged(); });
	connect(maxSourcesSpin_, &QSpinBox::valueChanged, this, [onChanged](int) { onChanged(); });
	connect(confidenceSpin_, &QDoubleSpinBox::valueChanged, this, [onChanged](double) { onChanged(); });
	connect(analysisWidthSpin_, &QSpinBox::valueChanged, this, [onChanged](int) { onChanged(); });
	connect(debugCheck_, &QCheckBox::toggled, this, [this, onChanged](bool) {
		onChanged();
		if (preview_ && !debugCheck_->isChecked())
			preview_->Clear();
	});

	connect(analyzeButton_, &QPushButton::clicked, this, [] {
		if (AnalysisManager *manager = AnalysisManager::Instance())
			manager->RequestAnalysis(true);
	});

	connect(createButton_, &QPushButton::clicked, this, [this] {
		const int count = maxSourcesSpin_->value();
		const int created = EnsureParticipantSources(count);
		ShowActionMessage(QStringLiteral("%1 %2").arg(created).arg(Tr("Dock.CreateSources.Done")));
		RefreshSlotList(count);
	});

	connect(addToSceneButton_, &QPushButton::clicked, this, [this] {
		const int count = maxSourcesSpin_->value();

		/* Create first, in case "Create Participant Sources" was not pressed. */
		EnsureParticipantSources(count);

		int alreadyPresent = 0;
		const int added = AddParticipantSourcesToCurrentScene(count, alreadyPresent);

		if (added == 0 && alreadyPresent == 0)
			ShowActionMessage(Tr("Dock.AddToScene.Failed"));
		else
			ShowActionMessage(QStringLiteral("%1 %2, %3 %4")
						  .arg(added)
						  .arg(Tr("Dock.AddToScene.Added"))
						  .arg(alreadyPresent)
						  .arg(Tr("Dock.AddToScene.Skipped")));

		RefreshSlotList(count);
	});

	connect(removeButton_, &QPushButton::clicked, this, [this] {
		RemoveAllParticipantSources();
		RefreshSlotList(maxSourcesSpin_->value());
	});

	connect(captureReferencesButton_, &QPushButton::clicked, this, [this] {
		if (AnalysisManager *manager = AnalysisManager::Instance()) {
			manager->RequestReferenceCapture();
			ShowActionMessage(Tr("Dock.Tracking.CaptureRequested"));
		}
	});

	connect(slotList_, &QListWidget::currentRowChanged, this, [this](int row) {
		AnalysisManager *manager = AnalysisManager::Instance();
		if (!manager || row < 0)
			return;
		const std::vector<ParticipantTrackingSlot> tracking = manager->TrackingSlots(maxSourcesSpin_->value());
		if (row < static_cast<int>(tracking.size()))
			slotLabelEdit_->setText(QString::fromStdString(tracking[static_cast<size_t>(row)].label));
	});

	connect(saveLabelButton_, &QPushButton::clicked, this, [this] {
		const int slot = SelectedLogicalSlot();
		if (slot < 0) {
			ShowActionMessage(Tr("Dock.Tracking.SelectSlot"));
			return;
		}
		if (AnalysisManager *manager = AnalysisManager::Instance()) {
			manager->SetParticipantLabel(slot, slotLabelEdit_->text().toUtf8().constData());
			PersistManagerConfig();
			ShowActionMessage(Tr("Dock.Tracking.LabelSaved"));
			RefreshSlotList(maxSourcesSpin_->value());
		}
	});

	connect(assignReferenceButton_, &QPushButton::clicked, this, [this] {
		const int slot = SelectedLogicalSlot();
		if (slot < 0) {
			ShowActionMessage(Tr("Dock.Tracking.SelectSlot"));
			return;
		}
		if (AnalysisManager *manager = AnalysisManager::Instance()) {
			if (manager->RequestSlotReferenceCapture(detectedTileSpin_->value() - 1, slot))
				ShowActionMessage(Tr("Dock.Tracking.AssignmentRequested"));
		}
	});

	connect(clearReferenceButton_, &QPushButton::clicked, this, [this] {
		const int slot = SelectedLogicalSlot();
		if (slot < 0) {
			ShowActionMessage(Tr("Dock.Tracking.SelectSlot"));
			return;
		}
		if (AnalysisManager *manager = AnalysisManager::Instance()) {
			manager->ClearParticipantReferences(slot);
			PersistManagerConfig();
			ShowActionMessage(Tr("Dock.Tracking.Cleared"));
			RefreshSlotList(maxSourcesSpin_->value());
		}
	});
}

void SplitterDock::RefreshSourceList()
{
	AnalysisManager *manager = AnalysisManager::Instance();

	std::vector<SourceEntry> entries;
	obs_enum_sources(CollectSource, &entries);
	obs_enum_scenes(CollectSource, &entries);
	SortSourceEntries(entries);

	const QString currentName = manager ? QString::fromStdString(manager->InputSourceName())
					    : inputCombo_->currentData().toString();

	const bool previous = updating_;
	updating_ = true;

	inputCombo_->clear();
	inputCombo_->addItem(Tr("Dock.NoSource"), QString());

	int selected = 0;
	for (const SourceEntry &entry : entries) {
		/* Label is decorated; item data stays the exact source name. */
		const QString label = entry.isScene ? entry.name + QStringLiteral("   ") + Tr("Dock.SceneSuffix")
						    : entry.name;
		inputCombo_->addItem(label, entry.name);
		if (entry.name == currentName)
			selected = inputCombo_->count() - 1;
	}

	/* Keep a missing remembered source listed so the user sees what we are waiting for. */
	if (selected == 0 && !currentName.isEmpty()) {
		inputCombo_->addItem(currentName + QStringLiteral(" ") + Tr("Dock.Missing"), currentName);
		selected = inputCombo_->count() - 1;
	}

	inputCombo_->setCurrentIndex(selected);
	updating_ = previous;
}

void SplitterDock::ReloadFromManager()
{
	AnalysisManager *manager = AnalysisManager::Instance();
	if (!manager)
		return;

	const AnalyzerSettings settings = manager->Settings();

	const bool previous = updating_;
	updating_ = true;

	modeCombo_->setCurrentIndex(settings.mode == AnalysisMode::Manual ? 1 : 0);
	intervalSpin_->setValue(settings.intervalSeconds);
	confirmationsSpin_->setValue(settings.confirmationsRequired);
	disappearanceSpin_->setValue(settings.disappearanceDelaySeconds);
	maxSourcesSpin_->setValue(settings.maximumParticipantSources);
	confidenceSpin_->setValue(settings.minimumConfidence);
	analysisWidthSpin_->setValue(settings.analysisWidth);
	debugCheck_->setChecked(settings.debugEnabled);

	intervalSpin_->setEnabled(settings.mode == AnalysisMode::Automatic);

	updating_ = previous;

	RefreshSourceList();
	RefreshSlotList(settings.maximumParticipantSources);
	const int selectedSlot = SelectedLogicalSlot();
	const std::vector<ParticipantTrackingSlot> tracking =
		manager->TrackingSlots(settings.maximumParticipantSources);
	if (selectedSlot >= 0 && selectedSlot < static_cast<int>(tracking.size()))
		slotLabelEdit_->setText(QString::fromStdString(tracking[static_cast<size_t>(selectedSlot)].label));
	lastPersistedTrackingRevision_ = manager->TrackingRevision();
}

void SplitterDock::PushSettingsToManager()
{
	AnalysisManager *manager = AnalysisManager::Instance();
	if (!manager)
		return;

	AnalyzerSettings settings = manager->Settings();

	settings.mode = modeCombo_->currentData().toString() == QLatin1String("manual") ? AnalysisMode::Manual
											: AnalysisMode::Automatic;
	settings.intervalSeconds = intervalSpin_->value();
	settings.confirmationsRequired = confirmationsSpin_->value();
	settings.disappearanceDelaySeconds = disappearanceSpin_->value();
	settings.maximumParticipantSources = maxSourcesSpin_->value();
	settings.minimumConfidence = static_cast<float>(confidenceSpin_->value());
	settings.analysisWidth = analysisWidthSpin_->value();
	settings.debugEnabled = debugCheck_->isChecked();

	manager->UpdateSettings(settings);

	intervalSpin_->setEnabled(settings.mode == AnalysisMode::Automatic);

	PersistManagerConfig();
}

void SplitterDock::PersistManagerConfig()
{
	AnalysisManager *manager = AnalysisManager::Instance();
	if (!manager)
		return;

	PluginConfig config;
	config.analyzer = manager->Settings();
	config.inputSourceName = manager->InputSourceName();
	const uint64_t trackingRevision = manager->TrackingRevision();
	config.tracking = manager->TrackingConfig();
	if (SavePluginConfig(config))
		/* Keep the revision seen before copying; a concurrent capture is saved next tick. */
		lastPersistedTrackingRevision_ = trackingRevision;
}

int SplitterDock::SelectedLogicalSlot() const
{
	return slotList_ ? slotList_->currentRow() : -1;
}

void SplitterDock::RefreshStatus()
{
	AnalysisManager *manager = AnalysisManager::Instance();
	if (!manager) {
		stateLabel_->setText(Tr("Dock.Status.Unavailable"));
		return;
	}

	const AnalysisStatus status = manager->Status();
	if (manager->TrackingRevision() != lastPersistedTrackingRevision_)
		PersistManagerConfig();

	stateLabel_->setText(QString::fromUtf8(ToString(status.state)));

	/* A button result stays visible a few seconds before analyser status retakes the label. */
	constexpr qint64 kActionMessageMs = 4000;
	if (actionMessageAge_.isValid() && actionMessageAge_.elapsed() < kActionMessageMs) {
		messageLabel_->setText(actionMessage_);
	} else {
		messageLabel_->setText(status.message.empty() ? QStringLiteral("-")
							      : QString::fromStdString(status.message));
	}

	if (status.mode == AnalysisMode::Automatic)
		countdownLabel_->setText(QStringLiteral("%1 s").arg(status.secondsUntilNextAnalysis, 0, 'f', 1));
	else
		countdownLabel_->setText(Tr("Dock.Status.ManualOnly"));

	tilesLabel_->setText(QStringLiteral("%1 %2 / %3 %4  (%5 %6/%7)")
				     .arg(status.detectedTileCount)
				     .arg(Tr("Dock.Status.Detected"))
				     .arg(status.appliedTileCount)
				     .arg(Tr("Dock.Status.Applied"))
				     .arg(Tr("Dock.Status.Confirm"))
				     .arg(status.pendingMatchCount)
				     .arg(status.confirmationsRequired));
	const int unmatched = manager->UnmatchedTileCount();
	if (unmatched > 0)
		tilesLabel_->setText(tilesLabel_->text() +
				     QStringLiteral("  -  %1 %2").arg(unmatched).arg(Tr("Dock.Status.Unmatched")));
	detectedTileSpin_->setMaximum(std::max(1, status.detectedTileCount));

	confidenceLabel_->setText(QStringLiteral("%1  (%2 ms)")
					  .arg(static_cast<double>(status.lastConfidence), 0, 'f', 2)
					  .arg(static_cast<qlonglong>(status.lastAnalysisDurationMs)));

	if (status.inputValid && status.inputWidth > 0) {
		resolutionLabel_->setText(QStringLiteral("%1x%2 -> %3x%4")
						  .arg(status.inputWidth)
						  .arg(status.inputHeight)
						  .arg(status.analysisWidth)
						  .arg(status.analysisHeight));
	} else {
		resolutionLabel_->setText(Tr("Dock.Status.NoInput"));
	}

	revisionLabel_->setText(QStringLiteral("#%1  (%2 ok / %3 failed)")
					.arg(static_cast<qulonglong>(status.appliedRevision))
					.arg(static_cast<qulonglong>(status.analysisCount))
					.arg(static_cast<qulonglong>(status.failureCount)));

	RefreshSlotList(maxSourcesSpin_->value());
	RefreshDebugPreview();
}

void SplitterDock::ShowActionMessage(const QString &text)
{
	actionMessage_ = text;
	actionMessageAge_.restart();
	messageLabel_->setText(text);
}

void SplitterDock::RefreshSlotList(int slotCount)
{
	/* Not named `slots`: Qt defines that as a keyword macro. */
	const std::vector<ParticipantSlotInfo> slotInfos = ListParticipantSlots(slotCount);

	const int selectedRow = slotList_->currentRow();
	if (slotList_->count() != static_cast<int>(slotInfos.size())) {
		slotList_->clear();
		for (size_t i = 0; i < slotInfos.size(); ++i)
			slotList_->addItem(QString());
		if (selectedRow >= 0 && selectedRow < slotList_->count())
			slotList_->setCurrentRow(selectedRow);
		else if (slotList_->count() > 0)
			slotList_->setCurrentRow(0);
	}

	for (size_t i = 0; i < slotInfos.size(); ++i) {
		const ParticipantSlotInfo &info = slotInfos[i];

		QString state;
		QColor colour;
		if (!info.exists) {
			state = Tr("Dock.Slot.Missing");
			colour = QColor(150, 150, 150);
		} else if (info.assigned) {
			state = Tr("Dock.Slot.Active");
			colour = QColor(90, 200, 120);
		} else {
			state = Tr("Dock.Slot.Inactive");
			colour = QColor(200, 160, 80);
		}

		QListWidgetItem *item = slotList_->item(static_cast<int>(i));
		if (!item)
			continue;

		QString name = QString::fromStdString(info.name);
		if (!info.label.empty())
			name += QStringLiteral(" (%1)").arg(QString::fromStdString(info.label));
		const QString reference = info.hasReference ? Tr("Dock.Slot.Reference") : Tr("Dock.Slot.NoReference");
		if (info.hasReference && info.assigned)
			state += QStringLiteral(", %1% %2")
					 .arg(static_cast<int>(std::round(info.trackingConfidence * 100.0f)))
					 .arg(Tr("Dock.Slot.Match"));
		if (info.exists) {
			const QString scene = info.inCurrentScene ? Tr("Dock.Slot.InScene")
								  : Tr("Dock.Slot.NotInScene");
			item->setText(QStringLiteral("%1  -  %2, %3, %4").arg(name, state, reference, scene));
		} else {
			item->setText(QStringLiteral("%1  -  %2, %3").arg(name, state, reference));
		}
		item->setForeground(colour);
	}

	/* Size to contents: a fixed cap scrolls the first slot out of sight, as if never created. */
	if (slotList_->count() > 0) {
		const int rowHeight = std::max(slotList_->sizeHintForRow(0), 16);
		const int frame = 2 * slotList_->frameWidth() + 4;
		const int wanted = rowHeight * slotList_->count() + frame;
		slotList_->setFixedHeight(std::min(wanted, 340));
	}
}

void SplitterDock::RefreshDebugPreview()
{
	AnalysisManager *manager = AnalysisManager::Instance();
	if (!manager || !manager->DebugEnabled()) {
		return;
	}

	AnalysisFrame frame;
	DetectionResult raw;
	DetectionDebug debug;
	if (!manager->CopyDebugSnapshot(frame, raw, debug)) {
		return;
	}

	/* QImage does not own the pixels; copy() before `frame` goes out of scope. */
	const QImage view(frame.rgba.data(), static_cast<int>(frame.width), static_cast<int>(frame.height),
			  static_cast<int>(frame.width * 4), QImage::Format_RGBA8888);

	preview_->SetSnapshot(view.copy(), raw.tiles, debug.rejected);
}

} // namespace dac
