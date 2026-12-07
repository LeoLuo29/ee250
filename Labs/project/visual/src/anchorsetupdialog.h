// "Anchor setup" window: where the anchors are, saved into config/anchors.json.
//
//   Manual     type in each anchor's tape-measured x, y, z and the room size.
//   Automatic  hold the mobile next to each anchor in turn; tools/survey.py
//              works out the positions (and each anchor's range offset) from
//              the anchor-to-anchor distances. Only the heights are typed in.
//
// Both modes fill the same table, which is what gets saved. The math runs in
// tools/survey.py (NumPy) as a separate process, like the calibration window.
//
// Written with AI assistance (Claude); reviewed and tested by the team.
#pragma once

#include "calibrationdialog.h"   // CalibrationSetup
#include "roomconfig.h"
#include "survey.h"

#include <QDialog>
#include <QHash>
#include <QProcess>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QGroupBox;
class QLabel;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QTableWidget;

namespace ips {

class AnchorSetupDialog : public QDialog {
    Q_OBJECT
public:
    AnchorSetupDialog(const RoomConfig &room, CalibrationSetup setup, QWidget *parent = nullptr);
    ~AnchorSetupDialog() override;

    // Every line from the mobile (rec = parseLine(line)).
    void addLine(const QString &line, const std::optional<Record> &rec);

    void setAutomatic(bool on);
    bool automatic() const;

    // What the table and room boxes currently say.
    RoomConfig tableRoom() const;
    void setTableRoom(const RoomConfig &room);
    QHash<int, double> offsets() const { return m_offsets; }

    // Automatic mode: record at anchorId (same as its Record button).
    bool recordAt(int anchorId);
    // Run tools/survey.py on the recordings; fills the table when done.
    // Asynchronous: surveyFinished() is emitted when it is done.
    void computeSurvey();
    // Write the table into anchors.json; true on success.
    bool save(QString *error = nullptr);

    bool busy() const { return m_proc.state() != QProcess::NotRunning; }
    SurveyRecorder &recorder() { return m_rec; }
    QString output() const { return m_procOutput; }

signals:
    void surveyFinished(bool ok);
    void saved(const RoomConfig &room);
    void closed();

public slots:
    void reject() override;

private:
    struct Row {
        QSpinBox *id;
        QDoubleSpinBox *x, *y, *z;
        QLabel *offset, *recorded;
        QPushButton *record;
    };

    QWidget *buildModeBox();
    QWidget *buildTableBox();
    QWidget *buildAutoBox();
    QWidget *buildSaveBox();
    void addRow(const Anchor &a);
    void removeSelectedRow();
    int rowOf(int anchorId) const;
    void refresh();
    void refreshOriginChoices();
    void fitRoomToAnchors();
    void onProcessFinished(int code, QProcess::ExitStatus status);
    void onProcessError(QProcess::ProcessError error);
    void setResult(const QString &html);

    CalibrationSetup m_setup;
    SurveyRecorder m_rec;
    QProcess m_proc;
    QString m_procOutput;
    QHash<int, double> m_offsets;   // from the last automatic survey

    QRadioButton *m_manualBtn = nullptr, *m_autoBtn = nullptr;
    QLabel *m_modeHelp = nullptr;
    QTableWidget *m_table = nullptr;
    QList<Row> m_rows;
    QDoubleSpinBox *m_roomX = nullptr, *m_roomY = nullptr, *m_roomZ = nullptr;
    QPushButton *m_addBtn = nullptr, *m_removeBtn = nullptr, *m_fitRoomBtn = nullptr;
    QGroupBox *m_autoBox = nullptr;
    QSpinBox *m_seconds = nullptr;
    QDoubleSpinBox *m_contact = nullptr;
    QComboBox *m_origin = nullptr, *m_xaxis = nullptr;
    QProgressBar *m_progress = nullptr;
    QLabel *m_live = nullptr;
    QPushButton *m_stopBtn = nullptr, *m_computeBtn = nullptr;
    QPlainTextEdit *m_out = nullptr;
    QCheckBox *m_saveOffsets = nullptr;
    QPushButton *m_saveBtn = nullptr;
    QLabel *m_result = nullptr;
};

}  // namespace ips
