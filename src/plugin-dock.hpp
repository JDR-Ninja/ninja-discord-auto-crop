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

#pragma once

#include <QElapsedTimer>
#include <QString>
#include <QWidget>

#include <cstdint>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSpinBox;
class QTimer;

namespace dac {

class DebugPreview;

/* Qt UI thread only; never blocks on analysis, it repaints from an AnalysisStatus snapshot. */
class SplitterDock : public QWidget {
	Q_OBJECT

public:
	explicit SplitterDock(QWidget *parent = nullptr);
	~SplitterDock() override;

	/* Qt UI thread. */
	void ReloadFromManager();

private:
	void BuildUi();
	void ConnectSignals();
	void RefreshSourceList();
	void PushSettingsToManager();
	void RefreshStatus();
	void RefreshSlotList(int slotCount);
	void RefreshDebugPreview();
	void PersistManagerConfig();
	int SelectedLogicalSlot() const;

	/* Qt UI thread. Shown until the periodic refresh retakes the label. */
	void ShowActionMessage(const QString &text);

	QString actionMessage_;
	QElapsedTimer actionMessageAge_;

	/* Stops ReloadFromManager() widget updates echoing back into the manager. */
	bool updating_ = false;

	QComboBox *inputCombo_ = nullptr;
	QPushButton *refreshSourcesButton_ = nullptr;
	QComboBox *modeCombo_ = nullptr;
	QSpinBox *intervalSpin_ = nullptr;
	QSpinBox *confirmationsSpin_ = nullptr;
	QSpinBox *disappearanceSpin_ = nullptr;
	QSpinBox *maxSourcesSpin_ = nullptr;
	QDoubleSpinBox *confidenceSpin_ = nullptr;
	QSpinBox *analysisWidthSpin_ = nullptr;
	QCheckBox *debugCheck_ = nullptr;

	QPushButton *analyzeButton_ = nullptr;
	QPushButton *createButton_ = nullptr;
	QPushButton *addToSceneButton_ = nullptr;
	QPushButton *removeButton_ = nullptr;
	QPushButton *captureReferencesButton_ = nullptr;
	QPushButton *assignReferenceButton_ = nullptr;
	QPushButton *clearReferenceButton_ = nullptr;
	QPushButton *saveLabelButton_ = nullptr;
	QLineEdit *slotLabelEdit_ = nullptr;
	QSpinBox *detectedTileSpin_ = nullptr;

	QLabel *stateLabel_ = nullptr;
	QLabel *messageLabel_ = nullptr;
	QLabel *countdownLabel_ = nullptr;
	QLabel *tilesLabel_ = nullptr;
	QLabel *confidenceLabel_ = nullptr;
	QLabel *resolutionLabel_ = nullptr;
	QLabel *revisionLabel_ = nullptr;

	QListWidget *slotList_ = nullptr;
	DebugPreview *preview_ = nullptr;

	QTimer *refreshTimer_ = nullptr;
	uint64_t lastPersistedTrackingRevision_ = 0;
};

} // namespace dac
