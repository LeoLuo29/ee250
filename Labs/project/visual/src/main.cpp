// IPS visualizer: live trace of the mobile ESP32.
//
//   ips_visual                          live, auto-detect the ESP32 serial port
//   ips_visual --port /dev/cu.usbmodem1101
//   ips_visual --replay ../eval/logs/20261201-101500_P3.csv --speed 4
//   ips_visual --list-ports

#include "mainwindow.h"
#include "sources.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>
#include <QTimer>

#include <cstdio>
#include <memory>

#ifndef IPS_PROJECT_ROOT
#define IPS_PROJECT_ROOT "."
#endif

namespace {

QTextStream &out() { static QTextStream s(stdout); return s; }
QTextStream &err() { static QTextStream s(stderr); return s; }

std::optional<ips::Truth> parseTruth(const QString &text, bool *ok) {
    *ok = true;
    if (text.isEmpty()) return std::nullopt;
    const QStringList parts = text.split(',');
    double v[3];
    *ok = parts.size() == 3;
    for (int i = 0; *ok && i < 3; ++i) v[i] = parts[i].trimmed().toDouble(ok);
    if (!*ok) return std::nullopt;
    return ips::Truth{v[0], v[1], v[2]};
}

}  // namespace

int main(int argc, char *argv[]) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("ips_visual");

    const QString root = QDir::cleanPath(IPS_PROJECT_ROOT);
    QCommandLineParser cli;
    cli.setApplicationDescription("Live trace of the mobile ESP32 (indoor positioning).");
    cli.addHelpOption();
    const QCommandLineOption portOpt("port", "Serial port of the mobile, or 'auto' (default).",
                                     "port", "auto");
    const QCommandLineOption baudOpt("baud", "Baud rate (default 115200).", "baud", "115200");
    const QCommandLineOption replayOpt("replay", "Replay a log file instead of live data.", "file");
    const QCommandLineOption speedOpt("speed", "Replay speed (default 1).", "x", "1");
    const QCommandLineOption configOpt("config", "Room + anchor coordinates.", "file",
                                       root + "/config/anchors.json");
    const QCommandLineOption trailOpt("trail", "Trail length in seconds (default 30).", "s", "30");
    const QCommandLineOption truthOpt("truth", "Ground-truth position to mark, e.g. 1.5,2,0.75.",
                                      "x,y,z");
    const QCommandLineOption logOpt("log", "Start logging to eval/logs/ immediately.");
    const QCommandLineOption labelOpt("label", "Label for the log file name.", "label");
    const QCommandLineOption listOpt("list-ports", "List serial ports and exit.");
    const QCommandLineOption pythonOpt(
        "python", "Python with NumPy, for tools/calib.py and tools/survey.py "
                  "(default: $IPS_PYTHON or python3).",
        "path", qEnvironmentVariable("IPS_PYTHON", "python3"));
    const QCommandLineOption calibOpt("calibrate", "Open the calibration window at startup.");
    const QCommandLineOption setupOpt("anchor-setup", "Open the anchor setup window at startup.");
    QCommandLineOption exitOpt("exit-after", "Quit after N seconds (testing).", "s");
    exitOpt.setFlags(QCommandLineOption::HiddenFromHelp);
    QCommandLineOption shotOpt("screenshot", "Save a screenshot before --exit-after quits.", "png");
    shotOpt.setFlags(QCommandLineOption::HiddenFromHelp);
    cli.addOptions({portOpt, baudOpt, replayOpt, speedOpt, configOpt, trailOpt, truthOpt,
                    logOpt, labelOpt, listOpt, pythonOpt, calibOpt, setupOpt, exitOpt, shotOpt});
    cli.process(app);

    if (cli.isSet(listOpt)) {
        const auto ports = ips::SerialSource::usablePorts();
        if (ports.isEmpty()) out() << "No serial ports found. Is the board plugged in?\n";
        for (const auto &p : ports) out() << ips::SerialSource::describePort(p) << '\n';
        return 0;
    }
    if (cli.isSet(replayOpt) && cli.isSet(portOpt)) {
        err() << "Use either --port or --replay, not both.\n";
        return 2;
    }

    QString error;
    const auto room = ips::RoomConfig::load(cli.value(configOpt), &error);
    if (!room) {
        err() << "Cannot load config " << cli.value(configOpt) << ": " << error << '\n';
        return 2;
    }
    bool ok = true;
    const auto truth = parseTruth(cli.value(truthOpt), &ok);
    if (!ok) { err() << "--truth must look like 1.5,2.0,0.75\n"; return 2; }
    const double trail = cli.value(trailOpt).toDouble(&ok);
    if (!ok || trail <= 0) { err() << "--trail must be a positive number\n"; return 2; }

    std::unique_ptr<ips::LineSource> source;
    if (cli.isSet(replayOpt)) {
        auto replay = std::make_unique<ips::ReplaySource>(cli.value(replayOpt),
                                                          cli.value(speedOpt).toDouble());
        if (!replay->loaded()) {
            err() << "Cannot open replay file: " << replay->errorString() << '\n';
            return 2;
        }
        source = std::move(replay);
    } else {
        source = std::make_unique<ips::SerialSource>(cli.value(portOpt),
                                                     cli.value(baudOpt).toInt());
    }

    ips::MainWindow window(source.get(), *room, trail, root + "/eval/logs",
                           root + "/eval/screenshots", truth);
    window.setCalibrationSetup(
        {root, QFileInfo(cli.value(configOpt)).absoluteFilePath(), cli.value(pythonOpt),
         root + "/eval/calib/" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss")});
    window.show();
    if (cli.isSet(calibOpt)) window.openCalibration();
    if (cli.isSet(setupOpt)) window.openAnchorSetup();
    source->start();
    if (cli.isSet(logOpt)) window.startLogging(cli.value(labelOpt));

    if (cli.isSet(exitOpt)) {
        const QString shot = cli.value(shotOpt);
        QTimer::singleShot(int(cli.value(exitOpt).toDouble() * 1000), &window, [&window, shot] {
            if (!shot.isEmpty()) {
                window.saveScreenshot(shot);
                if (auto *calib = window.calibrationDialog(); calib && calib->isVisible())
                    calib->grab().save(QString(shot).replace(".png", "_calib.png"));
                if (auto *setup = window.anchorSetupDialog(); setup && setup->isVisible())
                    setup->grab().save(QString(shot).replace(".png", "_setup.png"));
            }
            window.close();
        });
    }

    out() << "IPS visualizer - " << source->description() << ". Close the window or press Ctrl+C to quit (logs are flushed every line).\n";
    out().flush();
    return app.exec();
}
