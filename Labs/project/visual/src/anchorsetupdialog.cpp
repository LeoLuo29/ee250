#include "anchorsetupdialog.h"

#include "style.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <climits>

namespace ips {

namespace {

enum Col { kId, kX, kY, kZ, kOffset, kRecorded, kRecord, kCols };
constexpr double kMaxCoord = 50.0;   // m, generous for any room

QString colored(const QString &text, const QColor &c) {
    return QString("<span style='color:%1'>%2</span>").arg(c.name(), text.toHtmlEscaped());
}

QDoubleSpinBox *meters(double value, double max = kMaxCoord) {
    auto *b = new QDoubleSpinBox;
    b->setRange(0.0, max);
    b->setDecimals(2);
    b->setSingleStep(0.05);
    b->setSuffix(" m");
    b->setValue(value);
    return b;
}

const char *kManualHelp =
    "Pick a floor corner as (0, 0): x along one wall, y along the other, z up from the floor. "
    "Tape-measure each anchor's antenna (the middle of the board) and type it in, with the "
    "room size. Then <b>Save</b>.";

const char *kAutoHelp =
    "1. Type each anchor's <b>height z</b> (tape from the floor: radio can't measure height "
    "well).<br>"
    "2. For each anchor: hold the mobile's antenna right next to that anchor's antenna "
    "(a few cm), press <b>Record here</b>, and keep still, out of the way of the other "
    "anchors.<br>"
    "3. <b>Compute positions</b>, check them, then <b>Save</b>. This also measures each "
    "anchor's range offset (its calibration), so the mobile's distances get corrected too.";

}  // namespace

AnchorSetupDialog::AnchorSetupDialog(const RoomConfig &room, CalibrationSetup setup,
                                     QWidget *parent)
    : QDialog(parent), m_setup(std::move(setup)), m_rec(m_setup.sessionDir + "/survey") {
    setWindowTitle("Anchor setup");
    setModal(false);
    resize(760, 820);

    auto *lay = new QVBoxLayout(this);
    lay->addWidget(buildModeBox());
    lay->addWidget(buildTableBox(), 3);
    lay->addWidget(buildAutoBox(), 1);
    lay->addWidget(buildSaveBox());

    connect(&m_proc, &QProcess::finished, this, &AnchorSetupDialog::onProcessFinished);
    connect(&m_proc, &QProcess::errorOccurred, this, &AnchorSetupDialog::onProcessError);
    connect(&m_proc, &QProcess::readyRead, this, [this] {
        const QString chunk = QString::fromUtf8(m_proc.readAll());
        m_procOutput += chunk;
        m_out->moveCursor(QTextCursor::End);
        m_out->insertPlainText(chunk);
    });
    m_proc.setProcessChannelMode(QProcess::MergedChannels);
    m_proc.setWorkingDirectory(m_setup.projectRoot);

    setTableRoom(room);
    setAutomatic(false);
}

AnchorSetupDialog::~AnchorSetupDialog() {
    if (busy()) {
        m_proc.kill();
        m_proc.waitForFinished(1000);
    }
}

// ---------------------------------------------------------------------------
// layout

QWidget *AnchorSetupDialog::buildModeBox() {
    auto *box = new QGroupBox("Mode");
    auto *lay = new QVBoxLayout(box);
    auto *row = new QHBoxLayout;
    m_manualBtn = new QRadioButton("Manual: enter measured positions");
    m_autoBtn = new QRadioButton("Automatic: measure with the mobile");
    row->addWidget(m_manualBtn);
    row->addWidget(m_autoBtn);
    row->addStretch(1);
    lay->addLayout(row);
    m_modeHelp = new QLabel;
    m_modeHelp->setWordWrap(true);
    m_modeHelp->setTextFormat(Qt::RichText);
    lay->addWidget(m_modeHelp);
    connect(m_autoBtn, &QRadioButton::toggled, this, [this](bool on) { setAutomatic(on); });
    return box;
}

QWidget *AnchorSetupDialog::buildTableBox() {
    auto *box = new QGroupBox("Anchors and room");
    auto *lay = new QVBoxLayout(box);
    m_table = new QTableWidget(0, kCols);
    m_table->setHorizontalHeaderLabels(
        {"ID", "x", "y", "z (height)", "Offset", "Recorded", ""});
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setStretchLastSection(false);
    m_table->setMinimumHeight(260);
    m_table->horizontalHeaderItem(kOffset)->setToolTip(
        "Range offset from the automatic survey: how much longer this anchor reads than the "
        "true distance. Saved as its calibration (cal.b_m = -offset).");
    lay->addWidget(m_table);

    auto *row = new QHBoxLayout;
    m_addBtn = new QPushButton("Add anchor");
    connect(m_addBtn, &QPushButton::clicked, this, [this] {
        int next = 0;
        while (rowOf(next) >= 0 && next < 7) ++next;
        Anchor a;
        a.id = next;
        addRow(a);
        refreshOriginChoices();
        refresh();
    });
    m_removeBtn = new QPushButton("Remove selected");
    connect(m_removeBtn, &QPushButton::clicked, this, [this] { removeSelectedRow(); });
    row->addWidget(m_addBtn);
    row->addWidget(m_removeBtn);
    row->addStretch(1);
    lay->addLayout(row);

    auto *roomRow = new QHBoxLayout;
    roomRow->addWidget(new QLabel("Room size x, y, z:"));
    m_roomX = meters(5.0);
    m_roomY = meters(4.0);
    m_roomZ = meters(2.7);
    roomRow->addWidget(m_roomX);
    roomRow->addWidget(m_roomY);
    roomRow->addWidget(m_roomZ);
    m_fitRoomBtn = new QPushButton("Fit to anchors");
    m_fitRoomBtn->setToolTip("Smallest room that contains every anchor");
    connect(m_fitRoomBtn, &QPushButton::clicked, this, [this] { fitRoomToAnchors(); });
    roomRow->addWidget(m_fitRoomBtn);
    roomRow->addStretch(1);
    lay->addLayout(roomRow);
    return box;
}

QWidget *AnchorSetupDialog::buildAutoBox() {
    m_autoBox = new QGroupBox("Automatic survey");
    auto *lay = new QVBoxLayout(m_autoBox);
    auto *form = new QFormLayout;

    m_seconds = new QSpinBox;
    m_seconds->setRange(5, 300);
    m_seconds->setValue(15);
    m_seconds->setSuffix(" s");
    m_seconds->setMaximumWidth(110);
    form->addRow("Record per anchor", m_seconds);

    m_contact = meters(0.05, 1.0);
    m_contact->setMaximumWidth(110);
    m_contact->setToolTip("Distance between the two antennas while the mobile is held there");
    form->addRow("Mobile-to-anchor gap", m_contact);

    auto *axes = new QHBoxLayout;
    m_origin = new QComboBox;
    m_xaxis = new QComboBox;
    axes->addWidget(new QLabel("origin at"));
    axes->addWidget(m_origin);
    axes->addWidget(new QLabel(", x axis toward"));
    axes->addWidget(m_xaxis);
    axes->addStretch(1);
    form->addRow("Axes", axes);
    lay->addLayout(form);

    auto *row = new QHBoxLayout;
    m_progress = new QProgressBar;
    m_progress->setRange(0, 1000);
    m_progress->setTextVisible(false);
    m_stopBtn = new QPushButton("Stop and keep");
    connect(m_stopBtn, &QPushButton::clicked, this, [this] {
        m_rec.finishNow();
        refresh();
    });
    m_computeBtn = new QPushButton("Compute positions");
    connect(m_computeBtn, &QPushButton::clicked, this, [this] { computeSurvey(); });
    row->addWidget(m_progress, 1);
    row->addWidget(m_stopBtn);
    row->addWidget(m_computeBtn);
    lay->addLayout(row);

    m_live = new QLabel;
    m_live->setWordWrap(true);
    m_live->setTextFormat(Qt::RichText);
    lay->addWidget(m_live);

    m_out = new QPlainTextEdit;
    m_out->setReadOnly(true);
    m_out->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_out->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    m_out->setPlaceholderText("tools/survey.py output appears here");
    m_out->setMaximumHeight(150);
    lay->addWidget(m_out, 1);
    return m_autoBox;
}

QWidget *AnchorSetupDialog::buildSaveBox() {
    auto *box = new QWidget;
    auto *lay = new QVBoxLayout(box);
    lay->setContentsMargins(0, 0, 0, 0);
    auto *row = new QHBoxLayout;
    m_saveOffsets = new QCheckBox("Also save the measured offsets as calibration");
    m_saveOffsets->setChecked(true);
    m_saveBtn = new QPushButton("Save to anchors.json");
    connect(m_saveBtn, &QPushButton::clicked, this, [this] { save(); });
    row->addWidget(m_saveOffsets);
    row->addStretch(1);
    row->addWidget(m_saveBtn);
    lay->addLayout(row);
    m_result = new QLabel;
    m_result->setWordWrap(true);
    m_result->setTextFormat(Qt::RichText);
    m_result->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lay->addWidget(m_result);
    return box;
}

// ---------------------------------------------------------------------------
// table

void AnchorSetupDialog::addRow(const Anchor &a) {
    const int r = m_table->rowCount();
    m_table->insertRow(r);
    Row row;
    row.id = new QSpinBox;
    row.id->setRange(0, 7);
    row.id->setValue(a.id);
    row.id->setPrefix("A");
    row.x = meters(a.x);
    row.y = meters(a.y);
    row.z = meters(a.z);
    row.offset = new QLabel;
    row.recorded = new QLabel;
    row.recorded->setTextFormat(Qt::RichText);
    row.record = new QPushButton("Record here");
    connect(row.id, &QSpinBox::valueChanged, this, [this] {
        refreshOriginChoices();
        refresh();
    });
    QSpinBox *idBox = row.id;
    connect(row.record, &QPushButton::clicked, this, [this, idBox] {
        if (m_rec.recording() && m_rec.currentAnchor() == idBox->value()) {
            m_rec.cancel();
            refresh();
        } else {
            recordAt(idBox->value());
        }
    });
    m_table->setCellWidget(r, kId, row.id);
    m_table->setCellWidget(r, kX, row.x);
    m_table->setCellWidget(r, kY, row.y);
    m_table->setCellWidget(r, kZ, row.z);
    m_table->setCellWidget(r, kOffset, row.offset);
    m_table->setCellWidget(r, kRecorded, row.recorded);
    m_table->setCellWidget(r, kRecord, row.record);
    m_rows << row;
}

void AnchorSetupDialog::removeSelectedRow() {
    const int r = m_table->currentRow();
    if (r < 0 || r >= m_rows.size()) return;
    m_rec.forget(m_rows[r].id->value());
    m_table->removeRow(r);   // deletes the cell widgets
    m_rows.removeAt(r);
    refreshOriginChoices();
    refresh();
}

int AnchorSetupDialog::rowOf(int anchorId) const {
    for (int r = 0; r < m_rows.size(); ++r)
        if (m_rows[r].id->value() == anchorId) return r;
    return -1;
}

RoomConfig AnchorSetupDialog::tableRoom() const {
    RoomConfig room;
    room.sizeX = m_roomX->value();
    room.sizeY = m_roomY->value();
    room.sizeZ = m_roomZ->value();
    for (const Row &row : m_rows) {
        Anchor a;
        a.id = row.id->value();
        a.x = row.x->value();
        a.y = row.y->value();
        a.z = row.z->value();
        room.anchors << a;
    }
    std::sort(room.anchors.begin(), room.anchors.end(),
              [](const Anchor &l, const Anchor &r) { return l.id < r.id; });
    return room;
}

void AnchorSetupDialog::setTableRoom(const RoomConfig &room) {
    m_table->setRowCount(0);
    m_rows.clear();
    for (const Anchor &a : room.anchors) addRow(a);
    m_roomX->setValue(room.sizeX);
    m_roomY->setValue(room.sizeY);
    m_roomZ->setValue(room.sizeZ);
    refreshOriginChoices();
    refresh();
}

void AnchorSetupDialog::fitRoomToAnchors() {
    double x = 0, y = 0, z = 0;
    for (const Row &row : m_rows) {
        x = std::max(x, row.x->value());
        y = std::max(y, row.y->value());
        z = std::max(z, row.z->value());
    }
    m_roomX->setValue(std::max(x, 0.01));
    m_roomY->setValue(std::max(y, 0.01));
    m_roomZ->setValue(std::max(z, m_roomZ->value()));
}

void AnchorSetupDialog::refreshOriginChoices() {
    QList<int> ids;
    for (const Row &row : m_rows) ids << row.id->value();
    std::sort(ids.begin(), ids.end());
    for (QComboBox *box : {m_origin, m_xaxis}) {
        const int keep = box->currentData().isValid() ? box->currentData().toInt() : -1;
        box->blockSignals(true);
        box->clear();
        for (int id : ids) box->addItem(QString("A%1").arg(id), id);
        const int at = box->findData(keep);
        if (at >= 0) box->setCurrentIndex(at);
        else if (box == m_xaxis && ids.size() > 1) box->setCurrentIndex(1);
        box->blockSignals(false);
    }
}

// ---------------------------------------------------------------------------
// modes and live state

void AnchorSetupDialog::setAutomatic(bool on) {
    if (m_autoBtn->isChecked() != on) {
        m_autoBtn->setChecked(on);   // re-enters through the toggled signal
        return;
    }
    m_manualBtn->setChecked(!on);
    if (!on) m_rec.cancel();
    m_modeHelp->setText(on ? kAutoHelp : kManualHelp);
    for (int c : {kOffset, kRecorded, kRecord}) m_table->setColumnHidden(c, !on);
    m_autoBox->setVisible(on);
    m_saveOffsets->setVisible(on);
    refresh();
}

bool AnchorSetupDialog::automatic() const { return m_autoBtn->isChecked(); }

bool AnchorSetupDialog::recordAt(int anchorId) {
    if (!automatic() || busy() || rowOf(anchorId) < 0) return false;
    QString error;
    if (!m_rec.start(anchorId, m_seconds->value(), &error)) {
        setResult(colored(error, style::kLinkBad));
        return false;
    }
    setResult({});
    refresh();
    return true;
}

void AnchorSetupDialog::addLine(const QString &line, const std::optional<Record> &rec) {
    if (!m_rec.recording()) return;
    m_rec.addLine(line, rec);
    refresh();
}

void AnchorSetupDialog::refresh() {
    const bool rec = m_rec.recording();
    const bool idle = !busy();
    QList<int> ids;
    for (const Row &row : m_rows) ids << row.id->value();

    for (const Row &row : m_rows) {
        const int id = row.id->value();
        row.offset->setText(m_offsets.contains(id)
                                ? QString(" %1 m ").arg(m_offsets.value(id), 0, 'f', 2)
                                : QString());
        const bool here = rec && m_rec.currentAnchor() == id;
        if (here) {
            row.recorded->setText(colored(QString("recording %1 s").arg(m_rec.elapsedSeconds(), 0, 'f', 0),
                                          style::kLinkWarn));
        } else if (m_rec.has(id)) {
            const QMap<int, int> good = m_rec.goodRanges(id);
            int fewest = INT_MAX;
            for (int other : ids)
                if (other != id) fewest = std::min(fewest, good.value(other, 0));
            if (fewest == INT_MAX) fewest = 0;
            const QColor c = fewest >= SurveyRecorder::kMinSamples ? style::kLinkGood : style::kLinkWarn;
            row.recorded->setText(colored(QString("done, fewest %1").arg(fewest), c));
            row.recorded->setToolTip("Good ranges to the other anchors from this spot; under "
                                     "8 for any anchor: record again, longer");
        } else {
            row.recorded->setText(colored("not yet", style::kLinkUnknown));
        }
        row.record->setText(here ? "Cancel" : (m_rec.has(id) ? "Record again" : "Record here"));
        row.record->setEnabled(idle && (!rec || here));
        row.id->setEnabled(!rec && idle);
    }

    m_progress->setValue(int(m_rec.progress() * 1000));
    m_stopBtn->setEnabled(rec);
    const int done = int(m_rec.recorded().size());
    m_computeBtn->setEnabled(!rec && idle && done >= 3);
    if (rec) {
        QStringList parts;
        const QMap<int, int> good = m_rec.goodRanges(m_rec.currentAnchor());
        for (int id : ids) {
            const int n = good.value(id, 0);
            parts << colored(QString("A%1 %2").arg(id).arg(n),
                             n >= SurveyRecorder::kMinSamples ? style::kLinkGood
                             : n > 0                          ? style::kLinkWarn
                                                              : style::kLinkUnknown);
        }
        m_live->setText(QString("Hold the mobile at <b>A%1</b>: %2 of %3 s. Good ranges: ")
                            .arg(m_rec.currentAnchor())
                            .arg(m_rec.elapsedSeconds(), 0, 'f', 0)
                            .arg(m_seconds->value()) +
                        parts.join(" &nbsp; "));
    } else {
        m_live->setText(done >= 3 || ids.size() < 3
                            ? QString("%1 of %2 anchors recorded.").arg(done).arg(ids.size())
                            : QString("%1 of %2 anchors recorded (at least 3 needed; record all "
                                      "of them for the best result).").arg(done).arg(ids.size()));
    }
    m_addBtn->setEnabled(!rec && idle && m_rows.size() < 8);
    m_removeBtn->setEnabled(!rec && idle);
    m_saveBtn->setEnabled(!rec && idle);
    m_saveOffsets->setEnabled(!m_offsets.isEmpty());
    m_origin->setEnabled(!rec && idle);
    m_xaxis->setEnabled(!rec && idle);
}

void AnchorSetupDialog::setResult(const QString &html) { m_result->setText(html); }

// ---------------------------------------------------------------------------
// survey and save

void AnchorSetupDialog::computeSurvey() {
    if (busy() || m_rec.recording()) return;
    const int origin = m_origin->currentData().toInt();
    const int xaxis = m_xaxis->currentData().toInt();
    if (origin == xaxis || !m_rec.has(origin) || !m_rec.has(xaxis)) {
        setResult(colored("Pick two different, recorded anchors for the origin and the x axis.",
                          style::kLinkBad));
        return;
    }
    QHash<int, double> heights;
    for (const Row &row : m_rows) heights.insert(row.id->value(), row.z->value());
    const QStringList args =
        m_rec.surveyArgs(heights, m_contact->value(), origin, xaxis, m_setup.configPath);
    m_procOutput.clear();
    m_out->setPlainText(QString("$ %1 %2\n\n").arg(m_setup.python, args.join(' ')));
    setResult("Computing...");
    m_proc.start(m_setup.python, args);
    refresh();
}

void AnchorSetupDialog::onProcessError(QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart) return;
    setResult(colored(QString("Could not run '%1'. Start the visualizer from a terminal where the "
                              "project's Python (with NumPy) is active, or pass --python "
                              "/path/to/python3.").arg(m_setup.python),
                      style::kLinkBad));
    emit surveyFinished(false);
    refresh();
}

void AnchorSetupDialog::onProcessFinished(int code, QProcess::ExitStatus status) {
    QString error;
    const auto fit = (status == QProcess::NormalExit && code == 0)
                         ? SurveyRecorder::parseOutput(m_procOutput, &error)
                         : std::nullopt;
    if (!fit) {
        QString msg = QString("tools/survey.py failed (exit code %1): see the output above.").arg(code);
        if (!error.isEmpty() && code == 0) msg += " " + error;
        if (m_procOutput.contains("No module named"))
            msg += QString(" '%1' is missing a package (NumPy?): pass --python "
                           "/path/to/venv/bin/python3.").arg(m_setup.python);
        setResult(colored(msg, style::kLinkBad));
        emit surveyFinished(false);
        refresh();
        return;
    }

    for (const Anchor &a : fit->anchors) {
        const int r = rowOf(a.id);
        if (r < 0) continue;
        m_rows[r].x->setValue(a.x);
        m_rows[r].y->setValue(a.y);
    }
    m_offsets = fit->offsets;
    m_roomX->setValue(fit->roomX);
    m_roomY->setValue(fit->roomY);
    m_roomZ->setValue(std::max(m_roomZ->value(), fit->roomZ));

    QString msg = QString("Positions filled in (anchor-to-anchor fit error %1 m). Check them "
                          "against the room, then <b>Save</b>.").arg(fit->rmsM, 0, 'f', 2);
    if (fit->rmsM > 0.5)
        msg += "<br>" + colored("The fit is poor: some paths are probably blocked. Record those "
                                "anchors again, or measure them by hand.", style::kLinkWarn);
    if (!fit->warnings.isEmpty())
        msg += QString("<br>%1 note%2 in the output above.")
                   .arg(fit->warnings.size()).arg(fit->warnings.size() == 1 ? "" : "s");
    setResult(msg);
    emit surveyFinished(true);
    refresh();
}

bool AnchorSetupDialog::save(QString *errorOut) {
    const RoomConfig room = tableRoom();
    QHash<int, double> offs;
    if (automatic() && m_saveOffsets->isChecked())
        for (const Anchor &a : room.anchors)
            if (m_offsets.contains(a.id)) offs.insert(a.id, m_offsets.value(a.id));

    QString error;
    if (!room.save(m_setup.configPath, offs, &error)) {
        setResult(colored("Not saved: " + error, style::kLinkBad));
        if (errorOut) *errorOut = error;
        return false;
    }
    setResult(QString("<b style='color:%1'>Saved to anchors.json%2.</b> Now rebuild and flash "
                      "the <b>mobile</b> (close the visualizer first: it holds the serial port). "
                      "The anchors don't need reflashing.")
                  .arg(style::kLinkGood.name(), offs.isEmpty() ? "" : ", with offsets"));
    emit saved(room);
    return true;
}

void AnchorSetupDialog::reject() {
    m_rec.cancel();
    if (busy()) m_proc.kill();
    refresh();
    emit closed();
    QDialog::reject();
}

}  // namespace ips
