// Main window: views, side panel, raw serial console, logging, replay controls.
#pragma once

#include "anchorsetupdialog.h"
#include "calibrationdialog.h"
#include "planeview.h"
#include "roomconfig.h"
#include "sources.h"
#include "tracemodel.h"

#include <QFile>
#include <QHash>
#include <QMainWindow>
#include <QSet>

#include <memory>
#include <optional>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSlider;
class QSpinBox;
class QTableWidget;
class QVBoxLayout;

namespace ips {

class ZStripView;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow(LineSource *source, RoomConfig room, double trailSeconds,
               QString logDir, QString screenshotDir, std::optional<Truth> truth,
               QWidget *parent = nullptr);
    ~MainWindow() override;

    QString startLogging(const QString &label);
    void stopLogging();
    QString saveScreenshot(const QString &path = {});

    // Where the calibration window finds tools/calib.py, the config and Python.
    void setCalibrationSetup(CalibrationSetup setup) { m_calibSetup = std::move(setup); }
    CalibrationDialog *openCalibration();
    CalibrationDialog *calibrationDialog() const { return m_calib; }
    // Anchor positions: manual entry or automatic survey (same setup as calibration).
    AnchorSetupDialog *openAnchorSetup();
    AnchorSetupDialog *anchorSetupDialog() const { return m_anchorSetup; }
    const RoomConfig &room() const { return m_room; }

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void onLine(const QString &raw);
    void onStatus(const QString &text);
    void refresh();
    void updateReadout();
    void updateTable();
    void updateConnections();
    QWidget *buildSidePanel();
    QWidget *buildReplayControls(ReplaySource *replay);
    QWidget *buildConsole();
    void addMethodBox(const QString &method);
    QWidget *buildRateControls();
    void updateRateControls();
    void sendToMobile(const QString &command);
    void setTruth(std::optional<Truth> truth);

    LineSource *m_source;
    RoomConfig m_room;
    TraceModel m_model;
    QSet<QString> m_enabled;
    QString m_logDir, m_screenshotDir;
    std::optional<Truth> m_truth;
    std::optional<Truth> m_cmdTruth;   // --truth, restored when calibration closes
    CalibrationSetup m_calibSetup;
    CalibrationDialog *m_calib = nullptr;
    AnchorSetupDialog *m_anchorSetup = nullptr;
    std::unique_ptr<QFile> m_log;
    quint64 m_frame = 0;

    PlaneView *m_topView = nullptr;
    PlaneView *m_sideView = nullptr;
    ZStripView *m_zStrip = nullptr;
    QLabel *m_status = nullptr;
    QLabel *m_mobileLink = nullptr;
    QLabel *m_stationsLink = nullptr;
    QVBoxLayout *m_methodsLayout = nullptr;
    QHash<QString, QCheckBox *> m_methodBoxes;
    QLabel *m_readout = nullptr;
    QLabel *m_info = nullptr;
    QTableWidget *m_table = nullptr;
    QLineEdit *m_logLabel = nullptr;
    QPushButton *m_logBtn = nullptr;
    QPushButton *m_consoleBtn = nullptr;
    QWidget *m_consolePanel = nullptr;
    QPlainTextEdit *m_console = nullptr;
    QCheckBox *m_consolePause = nullptr;
    QSlider *m_slider = nullptr;

    // Output-rate controls (live serial only).
    std::optional<MobileConfig> m_mobileCfg;   // from the mobile's last CFG line
    QSpinBox *m_rateSpin = nullptr;
    QPushButton *m_rateApply = nullptr;
    QPushButton *m_modeBtn = nullptr;
    QPushButton *m_deltaResetBtn = nullptr;
    QLabel *m_rateState = nullptr;
};

}  // namespace ips
