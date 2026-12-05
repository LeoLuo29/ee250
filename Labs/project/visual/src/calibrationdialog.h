// "Calibrate anchors" window: record the mobile at measured spots, then run
// tools/calib.py on them (preview, then save into config/anchors.json).
//
// The fit is done by tools/calib.py (NumPy), run as a separate process, so the
// visualizer stays a display layer and there is one calibration implementation.
#pragma once

#include "calibration.h"
#include "roomconfig.h"

#include <QDialog>
#include <QProcess>

class QDoubleSpinBox;
class QLabel;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTableWidget;

namespace ips {

struct CalibrationSetup {
    QString projectRoot;   // working directory for `python -m tools.calib`
    QString configPath;    // anchors.json: anchor positions in, calibration out
    QString python;        // interpreter that has NumPy (e.g. the project venv's)
    QString sessionDir;    // where this session's spot files go
};

class CalibrationDialog : public QDialog {
    Q_OBJECT
public:
    CalibrationDialog(const RoomConfig &room, CalibrationSetup setup, QWidget *parent = nullptr);
    ~CalibrationDialog() override;

    // Every line from the mobile (rec = parseLine(line)).
    void addLine(const QString &line, const std::optional<Record> &rec);

    // Start recording at the entered position (same as the Record button).
    bool startSpot();
    // Run tools/calib.py on the recorded spots; write = save into the config.
    // Asynchronous: calibFinished() is emitted when it is done.
    void runCalib(bool write);
    bool busy() const { return m_proc.state() != QProcess::NotRunning; }

    CalibrationRecorder &recorder() { return m_rec; }
    QString output() const;
    void setPosition(double x, double y, double z);

signals:
    void positionChanged(double x, double y, double z);   // spot being entered
    void calibFinished(bool ok, bool wrote);
    void closed();

public slots:
    void reject() override;   // window closed (button, Esc): drop a half-recorded spot

protected:
    void showEvent(QShowEvent *event) override;

private:
    QWidget *buildSpotBox();
    QWidget *buildSpotsTable();
    QWidget *buildFitBox();
    void onRecordClicked();
    void onSaveClicked();
    void onProcessFinished(int code, QProcess::ExitStatus status);
    void onProcessError(QProcess::ProcessError error);
    void refreshLive();
    void refreshSpots();
    void updateButtons();
    void emitPosition();
    QList<int> anchorIds() const;

    RoomConfig m_room;
    CalibrationSetup m_setup;
    CalibrationRecorder m_rec;
    QProcess m_proc;
    bool m_procWrites = false;
    QString m_procOutput;

    QDoubleSpinBox *m_x = nullptr, *m_y = nullptr, *m_z = nullptr;
    QSpinBox *m_seconds = nullptr;
    QPushButton *m_recordBtn = nullptr;
    QPushButton *m_stopBtn = nullptr;
    QProgressBar *m_progress = nullptr;
    QLabel *m_live = nullptr;
    QTableWidget *m_spots = nullptr;
    QPushButton *m_removeBtn = nullptr;
    QPushButton *m_previewBtn = nullptr;
    QPushButton *m_saveBtn = nullptr;
    QLabel *m_hint = nullptr;
    QLabel *m_result = nullptr;
    QPlainTextEdit *m_out = nullptr;
};

}  // namespace ips
