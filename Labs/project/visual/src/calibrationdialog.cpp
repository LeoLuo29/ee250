#include "calibrationdialog.h"

#include "style.h"

#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>

namespace ips {

namespace {

constexpr int kRecommendedSpots = 4;

QString colored(const QString &text, const QColor &c) {
    return QString("<span style='color:%1'>%2</span>").arg(c.name(), text.toHtmlEscaped());
}

QDoubleSpinBox *coordBox(double max, double value) {
    auto *b = new QDoubleSpinBox;
    b->setRange(0.0, max);
    b->setDecimals(2);
    b->setSingleStep(0.05);
    b->setSuffix(" m");
    b->setValue(value);
    return b;
}

}  // namespace

CalibrationDialog::CalibrationDialog(const RoomConfig &room, CalibrationSetup setup,
                                     QWidget *parent)
    : QDialog(parent), m_room(room), m_setup(std::move(setup)), m_rec(m_setup.sessionDir) {
    setWindowTitle("Calibrate anchors");
    setModal(false);
    resize(620, 720);

    auto *lay = new QVBoxLayout(this);
    auto *intro = new QLabel(
        "Put the mobile <b>still</b> at a measured spot, enter its antenna position and press "
        "<b>Record spot</b>. Repeat at 4–6 spots at clearly different distances from the "
        "anchors (corners, middle, other heights). Keep a clear line of sight and step away "
        "from the mobile while it records.<br>"
        "<i>True distances come from the anchor positions in anchors.json: measure those "
        "first.</i>");
    intro->setWordWrap(true);
    intro->setTextFormat(Qt::RichText);
    lay->addWidget(intro);
    lay->addWidget(buildSpotBox());
    lay->addWidget(buildSpotsTable(), 1);
    lay->addWidget(buildFitBox(), 2);

    connect(&m_proc, &QProcess::finished, this, &CalibrationDialog::onProcessFinished);
    connect(&m_proc, &QProcess::errorOccurred, this, &CalibrationDialog::onProcessError);
    connect(&m_proc, &QProcess::readyRead, this, [this] {
        const QString chunk = QString::fromUtf8(m_proc.readAll());
        m_procOutput += chunk;
        m_out->moveCursor(QTextCursor::End);
        m_out->insertPlainText(chunk);
    });
    m_proc.setProcessChannelMode(QProcess::MergedChannels);
    m_proc.setWorkingDirectory(m_setup.projectRoot);

    refreshLive();
    refreshSpots();
}

CalibrationDialog::~CalibrationDialog() {
    if (busy()) {
        m_proc.kill();
        m_proc.waitForFinished(1000);
    }
}

QWidget *CalibrationDialog::buildSpotBox() {
    auto *box = new QGroupBox("1. Record spots");
    auto *lay = new QVBoxLayout(box);

    auto *form = new QFormLayout;
    auto *xyz = new QHBoxLayout;
    m_x = coordBox(m_room.sizeX, m_room.sizeX / 2);
    m_y = coordBox(m_room.sizeY, m_room.sizeY / 2);
    m_z = coordBox(m_room.sizeZ, std::min(0.75, m_room.sizeZ));
    for (auto *b : {m_x, m_y, m_z}) {
        connect(b, &QDoubleSpinBox::valueChanged, this, [this] { emitPosition(); });
        xyz->addWidget(b);
    }
    form->addRow("Mobile at x, y, z", xyz);
    m_seconds = new QSpinBox;
    m_seconds->setRange(5, 600);
    m_seconds->setValue(30);
    m_seconds->setSuffix(" s");
    form->addRow("Record for", m_seconds);
    lay->addLayout(form);

    auto *row = new QHBoxLayout;
    m_recordBtn = new QPushButton("Record spot");
    connect(m_recordBtn, &QPushButton::clicked, this, &CalibrationDialog::onRecordClicked);
    m_stopBtn = new QPushButton("Stop and keep");
    m_stopBtn->setToolTip("Finish this spot now and keep what was recorded");
    connect(m_stopBtn, &QPushButton::clicked, this, [this] {
        m_rec.finishNow();
        refreshSpots();
        refreshLive();
    });
    m_progress = new QProgressBar;
    m_progress->setRange(0, 1000);
    m_progress->setTextVisible(false);
    row->addWidget(m_recordBtn);
    row->addWidget(m_stopBtn);
    row->addWidget(m_progress, 1);
    lay->addLayout(row);

    m_live = new QLabel;
    m_live->setTextFormat(Qt::RichText);
    m_live->setWordWrap(true);
    lay->addWidget(m_live);
    return box;
}

QWidget *CalibrationDialog::buildSpotsTable() {
    auto *box = new QGroupBox("Recorded spots");
    auto *lay = new QVBoxLayout(box);
    m_spots = new QTableWidget(0, 4);
    m_spots->setHorizontalHeaderLabels({"#", "Mobile x, y, z (m)", "Fewest ranges", "File"});
    m_spots->verticalHeader()->setVisible(false);
    m_spots->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_spots->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_spots->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_spots->horizontalHeader()->setStretchLastSection(true);
    m_spots->verticalHeader()->setDefaultSectionSize(22);
    connect(m_spots, &QTableWidget::itemSelectionChanged, this, &CalibrationDialog::updateButtons);
    lay->addWidget(m_spots);

    auto *row = new QHBoxLayout;
    m_removeBtn = new QPushButton("Remove selected");
    connect(m_removeBtn, &QPushButton::clicked, this, [this] {
        m_rec.removeSpot(m_spots->currentRow());
        refreshSpots();
    });
    row->addWidget(m_removeBtn);
    row->addStretch(1);
    lay->addLayout(row);
    return box;
}

QWidget *CalibrationDialog::buildFitBox() {
    auto *box = new QGroupBox("2. Fit and save");
    auto *lay = new QVBoxLayout(box);
    auto *row = new QHBoxLayout;
    m_previewBtn = new QPushButton("Preview fit");
    m_previewBtn->setToolTip("Run tools/calib.py without changing anything");
    connect(m_previewBtn, &QPushButton::clicked, this, [this] { runCalib(false); });
    m_saveBtn = new QPushButton("Save to anchors.json");
    m_saveBtn->setToolTip("Run tools/calib.py --write: replaces each fitted anchor's cal (and rssi)");
    connect(m_saveBtn, &QPushButton::clicked, this, &CalibrationDialog::onSaveClicked);
    row->addWidget(m_previewBtn);
    row->addWidget(m_saveBtn);
    row->addStretch(1);
    lay->addLayout(row);

    m_hint = new QLabel;
    m_hint->setWordWrap(true);
    m_hint->setTextFormat(Qt::RichText);
    lay->addWidget(m_hint);

    m_out = new QPlainTextEdit;
    m_out->setReadOnly(true);
    m_out->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_out->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_out->setPlaceholderText("tools/calib.py output appears here");
    lay->addWidget(m_out, 1);

    m_result = new QLabel;
    m_result->setWordWrap(true);
    m_result->setTextFormat(Qt::RichText);
    m_result->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lay->addWidget(m_result);
    return box;
}

// ---------------------------------------------------------------------------

QList<int> CalibrationDialog::anchorIds() const {
    QList<int> ids;
    for (const Anchor &a : m_room.anchors) ids << a.id;
    return ids;
}

void CalibrationDialog::setPosition(double x, double y, double z) {
    m_x->setValue(x);
    m_y->setValue(y);
    m_z->setValue(z);
}

void CalibrationDialog::emitPosition() {
    emit positionChanged(m_x->value(), m_y->value(), m_z->value());
}

bool CalibrationDialog::startSpot() {
    QString error;
    if (!m_rec.start(m_x->value(), m_y->value(), m_z->value(), m_seconds->value(), &error)) {
        m_result->setText(colored(error, style::kLinkBad));
        return false;
    }
    m_result->clear();
    refreshLive();
    return true;
}

void CalibrationDialog::onRecordClicked() {
    if (m_rec.recording()) m_rec.cancel();
    else startSpot();
    refreshLive();
}

void CalibrationDialog::addLine(const QString &line, const std::optional<Record> &rec) {
    if (!m_rec.recording()) return;
    const bool done = m_rec.addLine(line, rec);
    if (done) refreshSpots();
    refreshLive();
}

void CalibrationDialog::refreshLive() {
    const bool rec = m_rec.recording();
    m_recordBtn->setText(rec ? "Cancel spot" : "Record spot");
    m_progress->setValue(int(m_rec.progress() * 1000));
    for (auto *w : std::initializer_list<QWidget *>{m_x, m_y, m_z, m_seconds})
        w->setEnabled(!rec);

    // Good ranges per anchor for the spot being recorded (or the last one).
    const CalSpot *spot = m_rec.current();
    if (!spot && !m_rec.spots().isEmpty()) spot = &m_rec.spots().last();
    QStringList parts;
    for (int id : anchorIds()) {
        const int n = spot ? spot->okSamples.value(id, 0) : 0;
        const QColor c = n >= CalibrationRecorder::kMinSamples ? style::kLinkGood
                         : n > 0                               ? style::kLinkWarn
                                                               : style::kLinkUnknown;
        parts << colored(QString("A%1 %2").arg(id).arg(n), c);
    }
    QString head;
    if (rec)
        head = QString("Recording spot %1: %2 of %3 s. Good ranges: ")
                   .arg(m_rec.current()->number)
                   .arg(m_rec.elapsedSeconds(), 0, 'f', 0)
                   .arg(m_seconds->value());
    else if (spot)
        head = QString("Spot %1 done. Good ranges: ").arg(spot->number);
    else
        head = "Not recording. Good ranges per anchor will show here: ";
    m_live->setText(head + parts.join(" &nbsp; ") +
                    QString(" <span style='color:#64748b'>(want ≥ %1 each)</span>")
                        .arg(CalibrationRecorder::kMinSamples));
    updateButtons();
}

void CalibrationDialog::refreshSpots() {
    const QList<int> ids = anchorIds();
    const auto &spots = m_rec.spots();
    m_spots->setRowCount(int(spots.size()));
    for (int row = 0; row < spots.size(); ++row) {
        const CalSpot &s = spots[row];
        const int fewest = s.fewestSamples(ids);
        const QStringList cells = {
            QString::number(s.number),
            QString("%1, %2, %3").arg(s.x, 0, 'f', 2).arg(s.y, 0, 'f', 2).arg(s.z, 0, 'f', 2),
            QString::number(fewest), QFileInfo(s.path).fileName()};
        for (int col = 0; col < cells.size(); ++col) {
            auto *item = new QTableWidgetItem(cells[col]);
            if (col == 2 && fewest < CalibrationRecorder::kMinSamples) {
                item->setForeground(style::kLinkWarn);
                item->setToolTip("Fewer good ranges than tools/calib.py wants for at least one "
                                 "anchor: record longer, or check that anchor's link.");
            }
            if (col == 3) item->setToolTip(s.path);
            m_spots->setItem(row, col, item);
        }
    }

    const int n = int(spots.size());
    if (n == 0)
        m_hint->setText("Record at least one spot to fit.");
    else if (n < kRecommendedSpots)
        m_hint->setText(colored(
            QString("%1 spot%2 so far: %3 recommended. With every anchor at one distance only, "
                    "just the offset b_m is fitted (a stays 1).")
                .arg(n).arg(n == 1 ? "" : "s").arg(kRecommendedSpots),
            style::kLinkWarn));
    else
        m_hint->setText(QString("%1 spots. Preview the fit, check it, then save.").arg(n));
    updateButtons();
}

void CalibrationDialog::updateButtons() {
    const bool rec = m_rec.recording();
    const bool idle = !busy();
    const bool haveSpots = !m_rec.spots().isEmpty();
    m_recordBtn->setEnabled(idle);
    m_stopBtn->setEnabled(rec);
    m_removeBtn->setEnabled(!rec && idle && m_spots->currentRow() >= 0 && haveSpots);
    m_previewBtn->setEnabled(!rec && idle && haveSpots);
    m_saveBtn->setEnabled(!rec && idle && haveSpots);
}

// ---------------------------------------------------------------------------
// running tools/calib.py

void CalibrationDialog::runCalib(bool write) {
    if (busy() || m_rec.spots().isEmpty()) return;
    const QStringList args = m_rec.calibArgs(m_setup.configPath, write);
    m_procWrites = write;
    m_procOutput.clear();
    m_out->setPlainText(QString("$ %1 %2\n\n").arg(m_setup.python, args.join(' ')));
    m_result->setText(write ? "Fitting and saving..." : "Fitting...");
    m_proc.start(m_setup.python, args);
    updateButtons();
}

void CalibrationDialog::onSaveClicked() {
    const auto answer = QMessageBox::question(
        this, "Save calibration",
        QString("Replace the cal (and, where fitted, rssi) values of the calibrated anchors in\n"
                "%1?\n\nEverything else in the file is kept.")
            .arg(m_setup.configPath));
    if (answer == QMessageBox::Yes) runCalib(true);
}

void CalibrationDialog::onProcessError(QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart) return;
    m_result->setText(colored(
        QString("Could not run '%1'. Start the visualizer from a terminal where the project's "
                "Python (with NumPy) is active, or pass --python /path/to/python3.")
            .arg(m_setup.python),
        style::kLinkBad));
    m_procWrites = false;
    emit calibFinished(false, false);
    updateButtons();
}

void CalibrationDialog::onProcessFinished(int code, QProcess::ExitStatus status) {
    const bool ok = status == QProcess::NormalExit && code == 0;
    const bool wrote = ok && m_procWrites;
    m_procWrites = false;

    if (!ok) {
        QString msg = QString("tools/calib.py failed (exit code %1): see the output above.").arg(code);
        if (m_procOutput.contains("No module named"))
            msg += QString(" '%1' is missing a package (NumPy?): start the visualizer from the "
                           "project venv, or pass --python /path/to/venv/bin/python3.")
                       .arg(m_setup.python);
        m_result->setText(colored(msg, style::kLinkBad));
    } else {
        const auto sigma = CalibrationRecorder::sigmaCmFromOutput(m_procOutput);
        const QString sigmaStep =
            sigma ? QString("set <b>IPS mobile → Typical FTM range error (sigma_r)</b> to "
                            "<b>%1</b> cm in <code>idf.py menuconfig</code>, then ").arg(*sigma)
                  : QString();
        if (wrote)
            m_result->setText(QString(
                "<b style='color:%1'>Saved to anchors.json.</b> To use it on the mobile: close "
                "the visualizer (it holds the serial port), %2rebuild and flash the mobile "
                "(<code>cd mobile &amp;&amp; idf.py -p &lt;port&gt; flash</code>). The anchors "
                "don't need reflashing.").arg(style::kLinkGood.name(), sigmaStep));
        else
            m_result->setText(
                "Preview only, nothing saved. Check each anchor: a near 1, b_m about minus "
                "its raw error, a small sigma after, and read any notes. Then <b>Save to "
                "anchors.json</b>.");
    }
    emit calibFinished(ok, wrote);
    updateButtons();
}

QString CalibrationDialog::output() const { return m_procOutput; }

// ---------------------------------------------------------------------------

void CalibrationDialog::showEvent(QShowEvent *event) {
    QDialog::showEvent(event);
    emitPosition();
}

void CalibrationDialog::reject() {
    m_rec.cancel();   // a half-recorded spot is useless once the window is gone
    refreshLive();
    emit closed();
    QDialog::reject();
}

}  // namespace ips
