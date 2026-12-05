// End-to-end test of the calibration window: record simulated spots with a
// known per-anchor FTM error, run the real tools/calib.py (preview, then save
// into a temporary copy of the config) and check that the error comes back.
// Runs offscreen; skipped if no Python with NumPy is available.
#include "calibrationdialog.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRandomGenerator>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <cmath>

using namespace ips;

namespace {

struct Cal { double a, b; };   // d_true = a * d_meas + b

// Anchors and their simulated hardware error (same idea as tests/test_calib.py).
const QList<Anchor> kAnchors = {{0, 0.0, 0.0, 0.2, {}}, {1, 5.0, 0.0, 2.5, {}},
                                {2, 5.0, 4.0, 0.2, {}}, {3, 0.0, 4.0, 2.5, {}},
                                {4, 2.5, 0.0, 1.3, {}}};
const QHash<int, Cal> kTrueCal = {{0, {1.00, -1.20}}, {1, {0.95, -0.60}}, {2, {1.05, -2.00}},
                                  {3, {1.00, -0.90}}, {4, {1.00, -1.50}}};
const QList<QList<double>> kSpots = {{1.0, 1.0, 0.75}, {4.0, 1.0, 0.75},
                                     {2.5, 3.0, 1.20}, {1.0, 3.2, 0.40}};

QString python() { return qEnvironmentVariable("IPS_PYTHON", "python3"); }

bool pythonHasNumpy() {
    QProcess p;
    p.start(python(), {"-c", "import numpy"});
    return p.waitForFinished(20000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

QString writeConfig(const QString &path) {
    QJsonArray anchors;
    for (const Anchor &a : kAnchors)
        anchors.append(QJsonObject{{"id", a.id}, {"bssid", ""}, {"x", a.x}, {"y", a.y}, {"z", a.z},
                                   {"cal", QJsonObject{{"a", 1.0}, {"b_m", 0.0}}},
                                   {"rssi", QJsonObject{{"p0_dbm", -40.0}, {"n", 2.5}}}});
    const QJsonObject root{{"room", QJsonObject{{"x", 5.0}, {"y", 4.0}, {"z", 2.7}}},
                           {"anchors", anchors}};
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return {};
    f.write(QJsonDocument(root).toJson());
    return path;
}

// About 35 s of the mobile ranging every anchor in turn while sitting at p.
QStringList spotLines(const QList<double> &p, QRandomGenerator &rng, qint64 &t) {
    QStringList lines;
    for (int round = 0; round < 100; ++round) {
        for (const Anchor &a : kAnchors) {
            const double dTrue = std::hypot(a.x - p[0], a.y - p[1], a.z - p[2]);
            const Cal c = kTrueCal[a.id];
            const double noise = (rng.generateDouble() - 0.5) * 0.4;   // +-20 cm
            const double meas = (dTrue - c.b) / c.a + noise;
            const int rssi = int(std::lround(-40 - 25 * std::log10(dTrue)));
            lines << QString("RNG,%1,%2,%3,0,%4,8,ok").arg(t).arg(a.id).arg(meas * 100, 0, 'f', 0).arg(rssi);
            t += 70;
        }
        lines << QString("RNG,%1,0,,,,0,timeout").arg(t);   // failures must be ignored
    }
    return lines;
}

}  // namespace

class CalibrationGuiTest : public QObject {
    Q_OBJECT

private slots:
    void recordsSpotsFitsAndSaves() {
        if (!pythonHasNumpy()) QSKIP("no Python with NumPy (set IPS_PYTHON)");
        QTemporaryDir tmp;
        const QString cfgPath = writeConfig(tmp.filePath("anchors.json"));
        QVERIFY(!cfgPath.isEmpty());
        QString error;
        const auto room = RoomConfig::load(cfgPath, &error);
        QVERIFY2(room, qPrintable(error));

        CalibrationDialog dlg(*room, {IPS_PROJECT_ROOT, cfgPath, python(), tmp.filePath("session")});
        QSignalSpy moved(&dlg, &CalibrationDialog::positionChanged);
        QRandomGenerator rng(42);
        qint64 t = 5000;
        for (const auto &p : kSpots) {
            dlg.setPosition(p[0], p[1], p[2]);
            QVERIFY(dlg.startSpot());
            for (const QString &l : spotLines(p, rng, t)) dlg.addLine(l, parseLine(l));
            QVERIFY(!dlg.recorder().recording());   // 30 s (default) reached
        }
        QVERIFY(moved.count() >= kSpots.size());
        QCOMPARE(dlg.recorder().spots().size(), kSpots.size());
        for (const CalSpot &s : dlg.recorder().spots())
            QVERIFY(s.fewestSamples({0, 1, 2, 3, 4}) >= CalibrationRecorder::kMinSamples);

        // Preview: fits, changes nothing.
        QSignalSpy done(&dlg, &CalibrationDialog::calibFinished);
        dlg.runCalib(false);
        QVERIFY(done.wait(60000));
        QCOMPARE(done.last(), QVariantList({true, false}));
        QVERIFY2(dlg.output().contains("sigma_r after correction"), qPrintable(dlg.output()));
        QVERIFY(CalibrationRecorder::sigmaCmFromOutput(dlg.output()));
        QCOMPARE(RoomConfig::load(cfgPath, &error)->anchors.size(), kAnchors.size());
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const auto arr = QJsonDocument::fromJson(f.readAll()).object()["anchors"].toArray();
            QCOMPARE(arr[0].toObject()["cal"].toObject()["b_m"].toDouble(), 0.0);   // untouched
        }

        // Save: the known error comes back for every anchor.
        dlg.runCalib(true);
        QVERIFY(done.wait(60000));
        QCOMPARE(done.last(), QVariantList({true, true}));
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const auto arr = QJsonDocument::fromJson(f.readAll()).object()["anchors"].toArray();
        QCOMPARE(arr.size(), kAnchors.size());
        for (const auto &v : arr) {
            const QJsonObject o = v.toObject();
            const Cal want = kTrueCal[o["id"].toInt()];
            const QJsonObject cal = o["cal"].toObject();
            QVERIFY2(std::abs(cal["a"].toDouble() - want.a) < 0.05,
                     qPrintable(QString("anchor %1 a=%2").arg(o["id"].toInt()).arg(cal["a"].toDouble())));
            QVERIFY2(std::abs(cal["b_m"].toDouble() - want.b) < 0.15,
                     qPrintable(QString("anchor %1 b=%2").arg(o["id"].toInt()).arg(cal["b_m"].toDouble())));
        }
        QVERIFY(RoomConfig::load(cfgPath, &error));   // still a valid config
    }

    void reportsMissingPython() {
        QTemporaryDir tmp;
        const QString cfgPath = writeConfig(tmp.filePath("anchors.json"));
        QString error;
        const auto room = RoomConfig::load(cfgPath, &error);
        QVERIFY(room);
        CalibrationDialog dlg(*room, {IPS_PROJECT_ROOT, cfgPath, "/nonexistent/python3",
                                      tmp.filePath("session")});
        QVERIFY(dlg.startSpot());
        dlg.recorder().finishNow();
        QSignalSpy done(&dlg, &CalibrationDialog::calibFinished);
        dlg.runCalib(false);
        QVERIFY(done.count() == 1 || done.wait(10000));
        QCOMPARE(done.last(), QVariantList({false, false}));
    }

    void closingDropsAHalfRecordedSpot() {
        QTemporaryDir tmp;
        const QString cfgPath = writeConfig(tmp.filePath("anchors.json"));
        QString error;
        const auto room = RoomConfig::load(cfgPath, &error);
        QVERIFY(room);
        CalibrationDialog dlg(*room, {IPS_PROJECT_ROOT, cfgPath, python(), tmp.filePath("s")});
        QSignalSpy closed(&dlg, &CalibrationDialog::closed);
        dlg.show();
        QVERIFY(dlg.startSpot());
        const QString path = dlg.recorder().current()->path;
        dlg.reject();   // Esc / window close
        QCOMPARE(closed.count(), 1);
        QVERIFY(!dlg.recorder().recording());
        QVERIFY(!QFile::exists(path));
    }
};

QTEST_MAIN(CalibrationGuiTest)
#include "test_calibration_gui.moc"
