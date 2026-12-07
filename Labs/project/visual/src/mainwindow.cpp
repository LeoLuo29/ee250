#include "mainwindow.h"

#include "style.h"
#include "zstripview.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QKeySequence>
#include <QScreen>
#include <QScrollArea>
#include <QShortcut>
#include <QGridLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace ips {

namespace {

constexpr int kFrameMs = 33;          // ~30 fps redraw
constexpr int kTableEvery = 6;        // anchor table at ~5 Hz
constexpr int kStatusCol = 4;         // anchor table: link status
constexpr int kConsoleLines = 3000;
constexpr int kCfgQueryEvery = 30;
constexpr int kWindowW = 1400, kWindowH = 860;   // preferred size, if the screen has room
constexpr int kSidePanelW = 350;    // ask the mobile for its settings ~1x/s until it answers

QString fmt(const std::optional<double> &v, int digits = 2) {
    return v ? QString::number(*v, 'f', digits) : QStringLiteral("  -  ");
}

QString timestamp() { return QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss"); }

}  // namespace

MainWindow::MainWindow(LineSource *source, RoomConfig room, double trailSeconds,
                       QString logDir, QString screenshotDir, std::optional<Truth> truth,
                       QWidget *parent)
    : QMainWindow(parent), m_source(source), m_room(std::move(room)), m_model(trailSeconds),
      m_logDir(std::move(logDir)), m_screenshotDir(std::move(screenshotDir)), m_truth(truth),
      m_cmdTruth(truth) {
    for (const QString &m : kKnownMethods) m_enabled.insert(m);
    setWindowTitle(QString("IPS visualizer - %1").arg(source->description()));

    m_topView = new PlaneView(PlaneView::Plane::XY, &m_model, &m_room, &m_enabled, m_truth);
    m_sideView = new PlaneView(PlaneView::Plane::XZ, &m_model, &m_room, &m_enabled, m_truth);
    m_zStrip = new ZStripView(&m_model, &m_room, &m_enabled, m_truth);

    auto *planes = new QSplitter(Qt::Horizontal);
    planes->addWidget(m_topView);
    planes->addWidget(m_sideView);
    planes->setStretchFactor(0, 3);
    planes->setStretchFactor(1, 2);

    auto *views = new QWidget;
    auto *vlay = new QVBoxLayout(views);
    vlay->setContentsMargins(0, 0, 0, 0);
    vlay->addWidget(planes, 4);
    vlay->addWidget(m_zStrip, 1);

    auto *upper = new QSplitter(Qt::Horizontal);
    upper->addWidget(views);
    // The side panel scrolls when the window is shorter than its contents,
    // so the window never has to be taller than the screen.
    auto *sideScroll = new QScrollArea;
    sideScroll->setWidget(buildSidePanel());
    sideScroll->setWidgetResizable(true);
    sideScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sideScroll->setFrameShape(QFrame::NoFrame);
    sideScroll->setMinimumWidth(kSidePanelW);
    upper->addWidget(sideScroll);
    upper->setStretchFactor(0, 4);
    upper->setStretchFactor(1, 1);

    m_consolePanel = buildConsole();
    auto *main = new QSplitter(Qt::Vertical);
    main->addWidget(upper);
    main->addWidget(m_consolePanel);
    main->setStretchFactor(0, 4);
    main->setStretchFactor(1, 1);
    setCentralWidget(main);

    connect(source, &LineSource::lineReceived, this, &MainWindow::onLine);
    connect(source, &LineSource::statusChanged, this, &MainWindow::onStatus);
    if (auto *replay = qobject_cast<ReplaySource *>(source)) {
        connect(replay, &ReplaySource::resetRequested, this, [this] { m_model.clear(); });
        connect(replay, &ReplaySource::progressChanged, this, [this](double f) {
            if (m_slider && !m_slider->isSliderDown()) m_slider->setValue(int(f * 1000));
        });
    }

    // Fit the screen we open on (minus the menu bar and Dock), centered.
    const QScreen *scr = screen() ? screen() : QGuiApplication::primaryScreen();
    if (scr) {
        const QRect avail = scr->availableGeometry();
        const int titleBar = 32;
        resize(qMin(kWindowW, avail.width() - 20), qMin(kWindowH, avail.height() - titleBar - 10));
        move(avail.x() + (avail.width() - width()) / 2,
             avail.y() + qMax(0, (avail.height() - height() - titleBar) / 2));
    } else {
        resize(kWindowW, kWindowH);
    }
    auto *minimize = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_M), this);   // Cmd+M on macOS
    connect(minimize, &QShortcut::activated, this, &QWidget::showMinimized);

    auto *timer = new QTimer(this);
    timer->setInterval(kFrameMs);
    connect(timer, &QTimer::timeout, this, &MainWindow::refresh);
    timer->start();
}

MainWindow::~MainWindow() { stopLogging(); }

// ---------------------------------------------------------------------------
// construction

QWidget *MainWindow::buildSidePanel() {
    auto *panel = new QWidget;
    auto *lay = new QVBoxLayout(panel);

    m_status = new QLabel(m_source->description());
    m_status->setWordWrap(true);
    lay->addWidget(m_status);

    auto *connBox = new QGroupBox("Connections");
    auto *connLay = new QVBoxLayout(connBox);
    m_mobileLink = new QLabel;
    m_mobileLink->setTextFormat(Qt::RichText);
    m_mobileLink->setWordWrap(true);
    m_stationsLink = new QLabel;
    m_stationsLink->setTextFormat(Qt::RichText);
    m_stationsLink->setWordWrap(true);
    connLay->addWidget(m_mobileLink);
    connLay->addWidget(m_stationsLink);
    // Don't squeeze the link texts when the panel is short: the anchor table
    // below scrolls instead.
    connBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    lay->addWidget(connBox);

    if (qobject_cast<SerialSource *>(m_source)) lay->addWidget(buildRateControls());

    auto *methodsBox = new QGroupBox("Methods");
    m_methodsLayout = new QVBoxLayout(methodsBox);
    for (const QString &m : kKnownMethods) addMethodBox(m);
    lay->addWidget(methodsBox);

    const QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    m_readout = new QLabel;
    m_readout->setTextFormat(Qt::RichText);
    m_readout->setFont(mono);
    m_readout->setWordWrap(true);   // long flag lists wrap instead of widening the panel
    lay->addWidget(m_readout);
    m_info = new QLabel;
    lay->addWidget(m_info);

    m_table = new QTableWidget(0, 6);
    m_table->setHorizontalHeaderLabels(
        {"Anchor", "x, y, z (m)", "Dist (m)", "RSSI", "Status", "Age (s)"});
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setStretchLastSection(true);
    m_table->verticalHeader()->setDefaultSectionSize(22);
    m_table->setMinimumHeight(32 + 24 * 5);   // header + 5 anchors visible
    lay->addWidget(m_table, 1);

    auto *trailRow = new QHBoxLayout;
    trailRow->addWidget(new QLabel("Trail length (s)"));
    auto *trailSpin = new QSpinBox;
    trailSpin->setRange(5, 600);
    trailSpin->setValue(int(m_model.trailSeconds()));
    connect(trailSpin, &QSpinBox::valueChanged, this,
            [this](int v) { m_model.setTrailSeconds(v); });
    trailRow->addWidget(trailSpin);
    lay->addLayout(trailRow);

    m_logLabel = new QLineEdit;
    m_logLabel->setPlaceholderText("log label, e.g. P3_h075");
    lay->addWidget(m_logLabel);

    auto *buttons = new QGridLayout;
    auto *clearBtn = new QPushButton("Clear trace");
    connect(clearBtn, &QPushButton::clicked, this, [this] { m_model.clearTrails(); });
    m_logBtn = new QPushButton("Start logging");
    connect(m_logBtn, &QPushButton::clicked, this, [this] {
        if (m_log) stopLogging(); else startLogging(m_logLabel->text());
    });
    auto *shotBtn = new QPushButton("Screenshot");
    connect(shotBtn, &QPushButton::clicked, this, [this] { saveScreenshot(); });
    m_consoleBtn = new QPushButton("Hide console");
    connect(m_consoleBtn, &QPushButton::clicked, this, [this] {
        const bool show = !m_consolePanel->isVisible();
        m_consolePanel->setVisible(show);
        m_consoleBtn->setText(show ? "Hide console" : "Show console");
    });
    buttons->addWidget(clearBtn, 0, 0);
    buttons->addWidget(m_logBtn, 0, 1);
    buttons->addWidget(shotBtn, 1, 0);
    buttons->addWidget(m_consoleBtn, 1, 1);
    auto *calibBtn = new QPushButton("Calibrate anchors…");
    calibBtn->setToolTip("Record the mobile at measured spots and fit each anchor's "
                         "range correction (tools/calib.py)");
    connect(calibBtn, &QPushButton::clicked, this, [this] { openCalibration(); });
    auto *setupBtn = new QPushButton("Anchor setup…");
    setupBtn->setToolTip("Where the anchors are: type in measured positions, or measure them "
                         "automatically with the mobile (tools/survey.py)");
    connect(setupBtn, &QPushButton::clicked, this, [this] { openAnchorSetup(); });
    buttons->addWidget(setupBtn, 2, 0);
    buttons->addWidget(calibBtn, 2, 1);
    auto *minBtn = new QPushButton("Minimize window");
    minBtn->setToolTip("Minimize to the Dock (Cmd+M)");
    connect(minBtn, &QPushButton::clicked, this, &QWidget::showMinimized);
    buttons->addWidget(minBtn, 3, 0, 1, 2);
    lay->addLayout(buttons);

    if (auto *replay = qobject_cast<ReplaySource *>(m_source))
        lay->addWidget(buildReplayControls(replay));
    return panel;
}

QWidget *MainWindow::buildRateControls() {
    auto *box = new QGroupBox("Mobile output");
    box->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    auto *lay = new QVBoxLayout(box);
    auto *row = new QHBoxLayout;
    m_rateSpin = new QSpinBox;
    m_rateSpin->setRange(kRateMinHz, kRateMaxHz);
    m_rateSpin->setSuffix(" Hz");
    m_rateSpin->setValue(14);
    m_rateSpin->setToolTip(QString("Position updates per second, %1 to %2").arg(kRateMinHz).arg(kRateMaxHz));
    m_rateApply = new QPushButton("Apply");
    connect(m_rateApply, &QPushButton::clicked, this,
            [this] { sendToMobile(rateCommand(m_rateSpin->value())); });
    m_modeBtn = new QPushButton("Switch mode");
    m_modeBtn->setToolTip("Measured: only real solves, so at most the radio's ~14 ranges/s.\n"
                          "Predicted: exactly the set rate; between ranges the position is\n"
                          "moved along the tracker's velocity (flag PREDICTED).");
    connect(m_modeBtn, &QPushButton::clicked, this, [this] {
        if (!m_mobileCfg) return;
        sendToMobile(modeCommand(m_mobileCfg->mode == kModePredicted ? kModeMeasured
                                                                       : kModePredicted));
    });
    row->addWidget(m_rateSpin, 1);
    row->addWidget(m_rateApply);
    row->addWidget(m_modeBtn);
    lay->addLayout(row);
    m_deltaResetBtn = new QPushButton("Reset yellow");
    m_deltaResetBtn->setStyleSheet(QString("QPushButton { color: %1; font-weight: bold; }"
                                           "QPushButton:disabled { color: #9ca3af; }")
                                       .arg(style::methodColor("delta").darker(130).name()));
    m_deltaResetBtn->setToolTip("Put the yellow trace (integrated changes) back at its start "
                                "point.\nDo it with the mobile AT the start point "
                                "(menuconfig IPS_DELTA_START_*, default: room center).");
    connect(m_deltaResetBtn, &QPushButton::clicked, this, [this] {
        sendToMobile(kDeltaResetCommand);
        m_model.clearTrail("delta");
    });
    lay->addWidget(m_deltaResetBtn);
    m_rateState = new QLabel;
    m_rateState->setTextFormat(Qt::RichText);
    m_rateState->setWordWrap(true);
    lay->addWidget(m_rateState);
    updateRateControls();
    return box;
}

void MainWindow::sendToMobile(const QString &command) {
    if (m_source->sendLine(command)) statusBar()->showMessage(QString("sent to mobile: %1").arg(command));
    else statusBar()->showMessage("cannot send: the mobile is not connected");
}

void MainWindow::updateRateControls() {
    if (!m_rateState) return;
    const bool ready = m_source->connected() && m_mobileCfg.has_value();
    m_rateSpin->setEnabled(ready);
    m_rateApply->setEnabled(ready);
    m_modeBtn->setEnabled(ready);
    m_deltaResetBtn->setEnabled(ready);
    if (!m_source->connected()) {
        m_rateState->setText("<span style='color:#64748b'>Connect the mobile to change its rate.</span>");
        return;
    }
    if (!m_mobileCfg) {
        m_rateState->setText("<span style='color:#64748b'>Asking the mobile for its settings... "
                             "(needs the mobile firmware with rate control)</span>");
        return;
    }
    const bool predicted = m_mobileCfg->mode == kModePredicted;
    m_modeBtn->setToolTip(QString("Switch to %1 mode.\n\n"
                                  "Measured: only real solves, so at most the radio's ~14 ranges/s.\n"
                                  "Predicted: exactly the set rate; between ranges the position is\n"
                                  "moved along the tracker's velocity (flag PREDICTED).")
                              .arg(predicted ? kModeMeasured : kModePredicted));
    const QString what = predicted
        ? QString("exactly %1 updates/s; between ranges the position is moved along its "
                  "velocity (flag PREDICTED).").arg(m_mobileCfg->rateHz)
        : QString("real solves only, at most %1/s and never faster than the radio "
                  "(~14 ranges/s).").arg(m_mobileCfg->rateHz);
    m_rateState->setText(QString("<b>Mobile: %1 Hz, %2</b><br><span style='color:#64748b'>%3</span>")
                             .arg(m_mobileCfg->rateHz).arg(m_mobileCfg->mode, what));
}

QWidget *MainWindow::buildReplayControls(ReplaySource *replay) {
    auto *box = new QGroupBox("Replay");
    auto *lay = new QVBoxLayout(box);
    auto *row = new QHBoxLayout;
    auto *playBtn = new QPushButton("Pause");
    connect(playBtn, &QPushButton::clicked, this, [replay, playBtn] {
        replay->setPaused(!replay->paused());
        playBtn->setText(replay->paused() ? "Play" : "Pause");
    });
    auto *speedBox = new QComboBox;
    const QStringList speeds = {"0.5x", "1x", "2x", "4x", "8x"};
    speedBox->addItems(speeds);
    const QString current = QString::number(replay->speed()) + "x";
    speedBox->setCurrentText(speeds.contains(current) ? current : "1x");
    connect(speedBox, &QComboBox::currentTextChanged, this, [replay](const QString &t) {
        replay->setSpeed(QString(t).remove('x').toDouble());
    });
    row->addWidget(playBtn);
    row->addWidget(speedBox);
    lay->addLayout(row);
    m_slider = new QSlider(Qt::Horizontal);
    m_slider->setRange(0, 1000);
    connect(m_slider, &QSlider::sliderReleased, this,
            [this, replay] { replay->seek(m_slider->value() / 1000.0); });
    lay->addWidget(m_slider);
    return box;
}

QWidget *MainWindow::buildConsole() {
    auto *box = new QWidget;
    auto *lay = new QVBoxLayout(box);
    lay->setContentsMargins(4, 0, 4, 4);
    auto *head = new QHBoxLayout;
    head->addWidget(new QLabel("Raw serial"));
    head->addStretch(1);
    m_consolePause = new QCheckBox("Pause");
    head->addWidget(m_consolePause);
    lay->addLayout(head);
    m_console = new QPlainTextEdit;
    m_console->setReadOnly(true);
    m_console->setMaximumBlockCount(kConsoleLines);
    m_console->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    lay->addWidget(m_console);
    return box;
}

void MainWindow::addMethodBox(const QString &method) {
    auto *cb = new QCheckBox(style::methodLabel(method));
    cb->setChecked(m_enabled.contains(method));
    cb->setStyleSheet(QString("QCheckBox { color: %1; font-weight: bold; }")
                          .arg(style::methodColor(method).name()));
    connect(cb, &QCheckBox::toggled, this, [this, method](bool on) {
        if (on) m_enabled.insert(method); else m_enabled.remove(method);
    });
    m_methodsLayout->addWidget(cb);
    m_methodBoxes.insert(method, cb);
}

// ---------------------------------------------------------------------------
// data

void MainWindow::onLine(const QString &raw) {
    const QString line = cleanLine(raw);
    if (!m_consolePause->isChecked()) m_console->appendPlainText(line);
    const double now = hostNowSeconds();
    m_model.noteLine(line, now);
    if (const auto cfg = parseConfigLine(line)) {
        m_mobileCfg = cfg;
        if (m_rateSpin) m_rateSpin->setValue(cfg->rateHz);
        updateRateControls();
        return;
    }
    const auto rec = parseLine(line);
    if (m_calib) m_calib->addLine(line, rec);
    if (m_anchorSetup) m_anchorSetup->addLine(line, rec);
    if (!rec) return;
    m_model.add(*rec, now);
    if (m_log) {
        m_log->write(line.toUtf8() + '\n');
        m_log->flush();
    }
    if (const auto *p = std::get_if<PosRecord>(&*rec); p && !m_methodBoxes.contains(p->method)) {
        m_enabled.insert(p->method);
        addMethodBox(p->method);
    }
}

void MainWindow::onStatus(const QString &text) {
    m_status->setText(text);
    statusBar()->showMessage(text);
}

// ---------------------------------------------------------------------------
// calibration

void MainWindow::setTruth(std::optional<Truth> truth) {
    m_truth = truth;
    m_topView->setTruth(truth);
    m_sideView->setTruth(truth);
    m_zStrip->setTruth(truth);
}

CalibrationDialog *MainWindow::openCalibration() {
    if (!m_calib) {
        m_calib = new CalibrationDialog(m_room, m_calibSetup, this);
        // Mark the spot being entered in the views, to check it against the live fix.
        connect(m_calib, &CalibrationDialog::positionChanged, this,
                [this](double x, double y, double z) { setTruth(Truth{x, y, z}); });
        connect(m_calib, &CalibrationDialog::closed, this, [this] { setTruth(m_cmdTruth); });
        connect(m_calib, &CalibrationDialog::calibFinished, this, [this](bool ok, bool wrote) {
            if (wrote) statusBar()->showMessage("calibration saved to anchors.json: reflash the mobile");
            else if (!ok) statusBar()->showMessage("calibration fit failed: see the calibration window");
        });
    }
    m_calib->show();
    m_calib->raise();
    m_calib->activateWindow();
    return m_calib;
}

AnchorSetupDialog *MainWindow::openAnchorSetup() {
    if (!m_anchorSetup) {
        m_anchorSetup = new AnchorSetupDialog(m_room, m_calibSetup, this);
        connect(m_anchorSetup, &AnchorSetupDialog::saved, this, [this](const RoomConfig &room) {
            // The views hold a pointer to m_room, so the map redraws with the new layout.
            m_room = room;
            m_topView->update();
            m_sideView->update();
            m_zStrip->update();
            updateTable();
            // The calibration window copied the old anchor list: rebuild it next time.
            if (m_calib && !m_calib->busy() && !m_calib->recorder().recording()) {
                m_calib->deleteLater();
                m_calib = nullptr;
            }
            statusBar()->showMessage("anchor positions saved to anchors.json: rebuild and flash the mobile");
        });
    }
    m_anchorSetup->show();
    m_anchorSetup->raise();
    m_anchorSetup->activateWindow();
    return m_anchorSetup;
}

// ---------------------------------------------------------------------------
// logging & screenshots

QString MainWindow::startLogging(const QString &rawLabel) {
    stopLogging();
    QString label;
    for (QChar c : rawLabel.trimmed())
        label += (c.isLetterOrNumber() || c == '-' || c == '_' || c == '.') ? c : QChar('_');
    QDir().mkpath(m_logDir);
    const QString path = QDir(m_logDir).filePath(
        label.isEmpty() ? timestamp() + ".csv" : QString("%1_%2.csv").arg(timestamp(), label));
    auto file = std::make_unique<QFile>(path);
    if (!file->open(QIODevice::WriteOnly | QIODevice::Text)) {
        statusBar()->showMessage(QString("cannot log to %1: %2").arg(path, file->errorString()));
        return {};
    }
    QString header = QString("# IPS log started %1\n# source: %2\n")
                         .arg(QDateTime::currentDateTime().toString(Qt::ISODate),
                              m_source->description());
    if (!label.isEmpty()) header += QString("# label: %1\n").arg(label);
    if (m_truth)
        header += QString("# truth: %1,%2,%3\n").arg(m_truth->x).arg(m_truth->y).arg(m_truth->z);
    file->write(header.toUtf8());
    file->flush();
    m_log = std::move(file);
    m_logBtn->setText("Stop logging");
    statusBar()->showMessage(QString("logging to %1").arg(path));
    return path;
}

void MainWindow::stopLogging() {
    if (!m_log) return;
    const QString path = m_log->fileName();
    m_log->close();
    m_log.reset();
    if (m_logBtn) m_logBtn->setText("Start logging");
    statusBar()->showMessage(QString("log saved: %1").arg(path));
}

QString MainWindow::saveScreenshot(const QString &path) {
    QString out = path;
    if (out.isEmpty()) {
        QDir().mkpath(m_screenshotDir);
        out = QDir(m_screenshotDir).filePath(QString("viz_%1.png").arg(timestamp()));
    }
    const QPixmap shot = grab();
    const bool ok = !shot.isNull() && shot.save(out);
    const QString msg = ok ? QString("screenshot saved: %1").arg(out)
                           : QString("could not save screenshot to %1").arg(out);
    statusBar()->showMessage(msg);
    qInfo().noquote() << msg;
    return ok ? out : QString();
}

// ---------------------------------------------------------------------------
// periodic refresh

void MainWindow::refresh() {
    ++m_frame;
    m_model.setSourceConnected(m_source->connected());
    if (m_rateState) {
        if (!m_source->connected()) m_mobileCfg.reset();   // may be another board next time
        else if (!m_mobileCfg && m_frame % kCfgQueryEvery == 1) m_source->sendLine(kConfigQuery);
    }
    m_topView->update();
    m_sideView->update();
    m_zStrip->update();
    updateReadout();
    if (m_frame % kTableEvery == 0) {
        updateTable();
        updateConnections();
        updateRateControls();
    }
}

void MainWindow::updateConnections() {
    const double now = hostNowSeconds();
    const MobileLink mobile = m_model.mobileLink(now);
    const auto dot = [](const QColor &c) {
        return QString("<span style='color:%1; font-size:16px'>&#9679;</span>").arg(c.name());
    };

    // --- mobile -------------------------------------------------------------
    QString where;
    if (auto *serial = qobject_cast<SerialSource *>(m_source))
        where = serial->connected() ? serial->openPort() : QString("searching for an ESP32 port...");
    else
        where = "log replay";
    QString detail = where;
    if (const auto last = m_model.lastLineHostTime())
        detail += QString(" &middot; last data %1 s ago").arg(now - *last, 0, 'f', 1);
    QString hint;
    switch (mobile) {
    case MobileLink::Disconnected:
        hint = "Plug in the mobile by USB. Close idf.py monitor if it holds the port."; break;
    case MobileLink::Silent:
        hint = "Board may be booting or stuck, or the baud rate is wrong."; break;
    case MobileLink::NotIps:
        hint = "Is the mobile firmware flashed? It must print RNG/POS lines."; break;
    case MobileLink::StationBoard:
        hint = "Plug in the mobile instead, or pick its port with --port."; break;
    case MobileLink::Receiving: break;
    }
    m_mobileLink->setText(
        QString("%1 <b>Mobile</b>: <span style='color:%2'>%3</span><br>"
                "<span style='color:#64748b'>%4%5</span>")
            .arg(dot(style::mobileLinkColor(mobile)), style::mobileLinkColor(mobile).name(),
                 style::mobileLinkText(mobile), detail, hint.isEmpty() ? "" : "<br>" + hint));

    // --- stations (judged from the mobile's ranges) --------------------------
    QList<int> ids;
    for (const Anchor &a : m_room.anchors) ids << a.id;
    for (int id : m_model.ranges().keys())
        if (!ids.contains(id)) ids << id;
    std::sort(ids.begin(), ids.end());

    int linked = 0;
    QString cells;
    for (qsizetype i = 0; i < ids.size(); ++i) {
        const StationLink link = m_model.stationLink(ids[i], now);
        if (link == StationLink::Linked) ++linked;
        const QString tag = m_room.anchor(ids[i]) ? QString("A%1").arg(ids[i])
                                                  : QString("A%1 (not in config)").arg(ids[i]);
        cells += QString("<td>%1 %2 <span style='color:%3'>%4</span></td>")
                     .arg(dot(style::stationLinkColor(link)), tag,
                          style::stationLinkColor(link).name(), style::stationLinkText(link));
        if (i % 2 == 1 || i == ids.size() - 1) cells += "</tr><tr>";
    }
    const QString summary = (mobile == MobileLink::Receiving)
        ? QString("%1/%2 linked").arg(linked).arg(ids.size())
        : QString("unknown until the mobile sends data");
    m_stationsLink->setText(QString("<b>Stations</b>: %1<table cellspacing=3><tr>%2</tr></table>")
                                .arg(summary, cells));
}

void MainWindow::updateReadout() {
    QString rows;
    for (const QString &m : m_model.methods()) {
        const auto p = m_model.latest(m);
        if (!p) continue;
        // Two lines per method: name + fit quality, then x/y/z (± 1 sigma).
        rows += QString("<tr><td><b style='color:%1'>%2</b> "
                        "<span style='color:#64748b'>n=%3 res=%4 %5</span></td></tr>")
                    .arg(style::methodColor(m).name(), style::methodLabel(m),
                         p->nAnchors ? QString::number(*p->nAnchors) : QString("-"),
                         fmt(p->residualM),
                         p->flags.isEmpty() ? QStringLiteral("ok") : p->flags.join(", "));
        rows += QString("<tr><td>x %1±%2 y %3±%4 z %5±%6</td></tr>")
                    .arg(fmt(p->x), fmt(p->sx, 1), fmt(p->y), fmt(p->sy, 1), fmt(p->z),
                         fmt(p->sz, 1));
    }
    m_readout->setText(rows.isEmpty() ? "<i>waiting for POS lines...</i>"
                                      : "<table cellspacing=2>" + rows + "</table>");
    QString info = QString("Updates: %1 Hz").arg(m_model.updateRateHz(hostNowSeconds()), 0, 'f', 1);
    if (m_log) info += QString("   logging: %1").arg(QFileInfo(m_log->fileName()).fileName());
    m_info->setText(info);
}

void MainWindow::updateTable() {
    const double now = hostNowSeconds();
    const auto ranges = m_model.ranges();
    QList<int> ids;
    for (const Anchor &a : m_room.anchors) ids << a.id;
    for (int id : ranges.keys())
        if (!ids.contains(id)) ids << id;
    std::sort(ids.begin(), ids.end());

    m_table->setRowCount(int(ids.size()));
    for (int row = 0; row < ids.size(); ++row) {
        const int id = ids[row];
        const Anchor *a = m_room.anchor(id);
        const QString pos = a ? QString("%1, %2, %3")
                                    .arg(a->x, 0, 'f', 1)
                                    .arg(a->y, 0, 'f', 1)
                                    .arg(a->z, 0, 'f', 1)
                              : QString("not in config");
        QStringList cells;
        if (const auto it = ranges.constFind(id); it == ranges.cend()) {
            cells = {QString("A%1").arg(id), pos, "-", "-", "no data", "-"};
        } else {
            const RangeRecord &r = it->record;
            cells = {QString("A%1").arg(id), pos,
                     r.distCm ? QString::number(*r.distCm / 100, 'f', 2) : QString("-"),
                     r.rssi ? QString::number(*r.rssi) : QString("-"), r.status,
                     QString::number(now - it->hostTime, 'f', 1)};
        }
        const StationLink link = m_model.stationLink(id, now);
        const QString rawStatus = cells[kStatusCol];   // last FTM status from the mobile
        if (link != StationLink::Unknown) cells[kStatusCol] = style::stationLinkText(link);
        for (int col = 0; col < cells.size(); ++col) {
            auto *item = new QTableWidgetItem(cells[col]);
            if (col == kStatusCol) {
                item->setForeground(style::stationLinkColor(link));
                item->setToolTip(QString("last FTM status: %1").arg(rawStatus));
            }
            else if (link != StationLink::Linked) item->setForeground(style::kAnchorInactive);
            m_table->setItem(row, col, item);
        }
    }
}

void MainWindow::closeEvent(QCloseEvent *event) {
    stopLogging();
    m_source->stop();
    QMainWindow::closeEvent(event);
}

}  // namespace ips
