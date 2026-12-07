// Unit tests for the non-GUI core: parser, config, view transform, trace model,
// calibration recorder.
#include "calibration.h"
#include "records.h"
#include "roomconfig.h"
#include "tracemodel.h"
#include "viewtransform.h"

#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

using namespace ips;

class CoreTest : public QObject {
    Q_OBJECT

private slots:
    // --- parser ---------------------------------------------------------------
    void parsesRange() {
        const auto rec = parseLine("RNG,12345,2,312.0,20800,-54,16,ok");
        QVERIFY(rec);
        const auto &r = std::get<RangeRecord>(*rec);
        QCOMPARE(r.tMs, 12345);
        QCOMPARE(r.anchor, 2);
        QCOMPARE(*r.distCm, 312.0);
        QCOMPARE(*r.rssi, -54);
        QVERIFY(r.ok());
    }

    void failedRangeHasNoDistance() {
        const auto rec = parseLine("RNG,100,1,,,,32,fail");
        QVERIFY(rec);
        const auto &r = std::get<RangeRecord>(*rec);
        QVERIFY(!r.distCm);
        QVERIFY(!r.ok());
    }

    void parsesPositionWithFlags() {
        const auto rec = parseLine(
            "POS,5000,ftm3d,1.920,2.410,0.780,0.4,0.4,1.1,0.18,5,Z_CLAMPED|FEW_ANCHORS");
        QVERIFY(rec);
        const auto &p = std::get<PosRecord>(*rec);
        QCOMPARE(p.method, QString("ftm3d"));
        QCOMPARE(*p.z, 0.78);
        QCOMPARE(*p.nAnchors, 5);
        QCOMPARE(p.flags, QStringList({"Z_CLAMPED", "FEW_ANCHORS"}));
    }

    void missingZUnderBadGeometry() {
        const auto rec = parseLine("POS,5000,ftm3d,1.9,2.4,nan,0.4,0.4,,0.2,4,BAD_GEOMETRY");
        QVERIFY(rec);
        const auto &p = std::get<PosRecord>(*rec);
        QVERIFY(!p.z);
        QVERIFY(!p.sz);
        QVERIFY(p.hasXY());
    }

    void parsesMobileConfig() {
        QCOMPARE(*parseConfigLine("CFG,20,predicted\r"), (MobileConfig{20, "predicted"}));
        QCOMPARE(*parseConfigLine("CFG,4,MEASURED"), (MobileConfig{4, "measured"}));
        QVERIFY(!parseConfigLine("CFG,3,measured"));     // below 4 Hz
        QVERIFY(!parseConfigLine("CFG,41,measured"));    // above 40 Hz
        QVERIFY(!parseConfigLine("CFG,10,fast"));
        QVERIFY(!parseConfigLine("CFG,10"));
        QVERIFY(!parseConfigLine("POS,1,ftm3d,1,1,1,,,,,5,"));
        QVERIFY(!parseLine("CFG,20,predicted"));         // not a data record
        QCOMPARE(rateCommand(25), QString("RATE,25"));
        QCOMPARE(modeCommand(kModePredicted), QString("MODE,predicted"));
    }

    void ignoresOtherLines_data() {
        QTest::addColumn<QString>("line");
        QTest::newRow("empty") << "";
        QTest::newRow("comment") << "# comment";
        QTest::newRow("esp_log") << "I (123) ips: started";
        QTest::newRow("human POS") << "POS  x= 1.92 m  y= 2.41 m  z= 0.78 m";
        QTest::newRow("heartbeat") << "HB,2,10,0";
        QTest::newRow("short RNG") << "RNG,1,2,3";
        QTest::newRow("bad number") << "RNG,abc,2,312,20800,-54,16,ok";
        QTest::newRow("no method") << "POS,1,,1,2,3,0,0,0,0,4,";
    }
    void ignoresOtherLines() {
        QFETCH(QString, line);
        QVERIFY(!parseLine(line));
    }

    void stripsAnsiAndCrLf() {
        const auto rec = parseLine("\x1b[0;32mRNG,1,0,100.0,6700,-40,16,ok\x1b[0m\r\n");
        QVERIFY(rec);
        QCOMPARE(std::get<RangeRecord>(*rec).anchor, 0);
    }

    void formatRoundTrip() {
        const Record recs[] = {
            RangeRecord{10, 3, 250.5, 16700, -61, 32, "ok"},
            RangeRecord{11, 4, {}, {}, {}, 32, "fail"},
            PosRecord{20, "rssi", 1.0, 2.0, {}, 1.1, 1.1, {}, 0.6, 5, {"X"}},
        };
        for (const Record &r : recs) {
            const auto back = parseLine(formatRecord(r));
            QVERIFY2(back.has_value(), qPrintable(formatRecord(r)));
            QVERIFY2(*back == r, qPrintable(formatRecord(r)));
        }
    }

    // --- config ---------------------------------------------------------------
    static QJsonObject json(const char *text) {
        return QJsonDocument::fromJson(QByteArray(text)).object();
    }

    void loadsValidConfig() {
        QString err;
        const auto cfg = RoomConfig::fromJson(json(R"({"room":{"x":5,"y":4,"z":2.7},
            "anchors":[{"id":1,"x":5,"y":0,"z":2.5},{"id":0,"x":0,"y":0,"z":0.2}]})"), &err);
        QVERIFY2(cfg, qPrintable(err));
        QCOMPARE(cfg->anchors.size(), 2);
        QCOMPARE(cfg->anchors[0].id, 0);           // sorted by id
        QVERIFY(cfg->anchor(1));
        QVERIFY(!cfg->anchor(7));
    }

    void rejectsAnchorOutsideRoom() {
        QString err;
        QVERIFY(!RoomConfig::fromJson(json(R"({"room":{"x":5,"y":4,"z":2.7},
            "anchors":[{"id":0,"x":6,"y":0,"z":0}]})"), &err));
        QVERIFY(err.contains("outside"));
    }

    void rejectsDuplicateIds() {
        QString err;
        QVERIFY(!RoomConfig::fromJson(json(R"({"room":{"x":5,"y":4,"z":2.7},
            "anchors":[{"id":0,"x":0,"y":0,"z":0},{"id":0,"x":1,"y":1,"z":1}]})"), &err));
    }

    void projectConfigLoads() {
        QString err;
        const auto cfg = RoomConfig::load(QStringLiteral(IPS_TEST_CONFIG), &err);
        QVERIFY2(cfg, qPrintable(err));
        QVERIFY(cfg->anchors.size() >= 4);
    }

    // --- view transform -------------------------------------------------------
    void transformRoundTripAndYUp() {
        const auto tf = ViewTransform::fit(5, 4, 600, 500, 40);
        const QPointF origin = tf.toPx(0, 0), top = tf.toPx(0, 4);
        QVERIFY(top.y() < origin.y());                         // v up = pixels up
        const QPointF back = tf.toWorld(tf.toPx(1.25, 3.5).x(), tf.toPx(1.25, 3.5).y());
        QVERIFY(qAbs(back.x() - 1.25) < 1e-9 && qAbs(back.y() - 3.5) < 1e-9);
    }

    void transformFitsInsideMargins() {
        const auto tf = ViewTransform::fit(5, 4, 600, 500, 40);
        const QPointF a = tf.toPx(0, 4), b = tf.toPx(5, 0);
        QVERIFY(a.x() >= 40 - 1e-9 && a.y() >= 40 - 1e-9);
        QVERIFY(b.x() <= 560 + 1e-9 && b.y() <= 460 + 1e-9);
    }

    // --- trace model ----------------------------------------------------------
    static PosRecord pos(qint64 t, double x, const QString &m = "ftm3d") {
        return PosRecord{t, m, x, 1.0, 0.5, 0.3, 0.3, 0.8, 0.1, 4, {}};
    }

    void trailIsPrunedByDeviceTime() {
        TraceModel m(10.0);
        for (int i = 0; i <= 20; ++i) m.add(pos(i * 1000, i), 0);
        const auto trail = m.trail("ftm3d");
        QCOMPARE(trail.front().tMs, 10000);   // only the last 10 s
        QCOMPARE(trail.back().tMs, 20000);
    }

    void deviceRebootClearsTrail() {
        TraceModel m(30.0);
        m.add(pos(50000, 1), 0);
        m.add(pos(51000, 2), 0);
        m.add(pos(200, 3), 0);                // t_ms jumped back: reboot
        QCOMPARE(m.trail("ftm3d").size(), size_t(1));
    }

    void methodsKnownFirst() {
        TraceModel m;
        m.add(pos(1, 1, "zzz"), 0);
        m.add(pos(1, 1, "rssi"), 0);
        m.add(pos(1, 1, "ftm3d"), 0);
        QCOMPARE(m.methods(), QStringList({"ftm3d", "rssi", "zzz"}));
        m.add(pos(1, 1, "delta"), 0);
        QCOMPARE(m.methods(), QStringList({"ftm3d", "rssi", "delta", "zzz"}));
    }

    void clearOneTrail() {
        TraceModel m;
        m.add(pos(1, 1, "delta"), 0);
        m.add(pos(1, 1, "ftm3d"), 0);
        m.clearTrail("delta");
        QVERIFY(m.trail("delta").empty());
        QCOMPARE(m.trail("ftm3d").size(), size_t(1));
    }

    void anchorActivityUsesLastGoodRange() {
        TraceModel m(30.0);   // linked window 2 s
        m.add(RangeRecord{1, 0, 300.0, 0, -50, 16, "ok"}, 100.0);
        QVERIFY(m.anchorActive(0, 101.0));
        m.add(RangeRecord{2, 0, {}, {}, {}, 16, "fail"}, 101.5);
        QVERIFY(m.anchorActive(0, 101.9));    // last good one is still fresh
        QVERIFY(!m.anchorActive(0, 103.0));
        QVERIFY(!m.anchorActive(5, 101.0));   // never seen
    }

    void updateRateCountsDistinctTimestamps() {
        TraceModel m;
        for (int i = 0; i < 10; ++i) {        // 10 updates, 3 methods each
            for (const char *meth : {"ftm3d", "fixedz", "rssi"}) m.add(pos(i * 500, 1, meth), 100.0 + i * 0.5);
        }
        QCOMPARE(m.updateRateHz(105.0, 5.0), 2.0);
    }

    // --- connection states ----------------------------------------------------
    void mobileLinkStates() {
        TraceModel m;                          // mobile silent after 3 s
        QCOMPARE(m.mobileLink(10.0), MobileLink::Disconnected);
        m.setSourceConnected(true);
        QCOMPARE(m.mobileLink(10.0), MobileLink::Silent);           // port open, nothing yet
        m.noteLine("I (12) boot: ESP-IDF v6.1", 10.0);
        QCOMPARE(m.mobileLink(10.5), MobileLink::NotIps);           // text, but no RNG/POS
        m.noteLine("ANCHOR,2,IPS_ANCHOR_2,aa:bb:cc:dd:ee:ff,6,20,0", 11.0);
        QCOMPARE(m.mobileLink(11.5), MobileLink::StationBoard);     // wrong board plugged in
        const QString rng = "RNG,1,0,300.0,0,-50,16,ok";
        m.noteLine(rng, 12.0);
        m.add(*parseLine(rng), 12.0);
        QCOMPARE(m.mobileLink(12.5), MobileLink::Receiving);
        QCOMPARE(m.mobileLink(16.0), MobileLink::Silent);           // stopped talking
        m.setSourceConnected(false);
        QCOMPARE(m.mobileLink(12.5), MobileLink::Disconnected);     // unplugged
    }

    void stationLinkStates() {
        TraceModel m;                          // linked 2 s, lost 5 s
        m.setSourceConnected(true);
        auto feed = [&](const QString &line, double t) { m.noteLine(line, t); m.add(*parseLine(line), t); };
        QCOMPARE(m.stationLink(0, 10.0), StationLink::Unknown);     // mobile not sending yet
        feed("RNG,1,0,300.0,0,-50,16,ok", 10.0);
        QCOMPARE(m.stationLink(0, 10.5), StationLink::Linked);
        QCOMPARE(m.stationLink(1, 10.5), StationLink::NeverSeen);   // configured, never ranged
        feed("RNG,2,0,,,,16,fail", 12.5);                           // keep the mobile "receiving"
        QCOMPARE(m.stationLink(0, 12.6), StationLink::Failing);     // tries, but fails
        feed("RNG,3,1,200.0,0,-45,16,ok", 18.0);                    // other anchor keeps data flowing
        QCOMPARE(m.stationLink(0, 18.1), StationLink::Lost);        // nothing from 0 for > 5 s
        QCOMPARE(m.stationLink(1, 18.1), StationLink::Linked);
    }

    // --- calibration recorder -----------------------------------------------------
    void calibRecordsUntilDurationByDeviceTime() {
        QTemporaryDir dir;
        CalibrationRecorder rec(dir.filePath("session"));
        QVERIFY(rec.start(1.0, 2.0, 0.75, 2.0));        // 2 s of the mobile's time
        auto feed = [&](const QString &l) { return rec.addLine(l, parseLine(l)); };
        QVERIFY(!feed("POS,1000,ftm3d,1,2,0.7,,,,0.1,5,"));   // ignored: not a range
        QVERIFY(!feed("I (123) ips_mobile: hello"));          // ignored: not a record
        QVERIFY(!feed("RNG,1000,0,250.0,0,-40,8,ok"));
        QVERIFY(!feed("RNG,1500,1,,,,8,novalid"));            // saved, but not counted
        QVERIFY(!feed("RNG,2000,1,310.0,0,-45,8,ok"));
        QCOMPARE(rec.progress(), 0.5);
        QVERIFY(feed("RNG,3000,0,251.0,0,-40,8,ok"));         // 2 s reached: spot done
        QVERIFY(!rec.recording());
        QCOMPARE(rec.spots().size(), 1);
        const CalSpot &s = rec.spots().first();
        QCOMPARE(s.number, 1);
        QCOMPARE(s.okSamples.value(0), 2);
        QCOMPARE(s.okSamples.value(1), 1);
        QCOMPARE(s.fewestSamples({0, 1}), 1);
        QCOMPARE(s.fewestSamples({0, 1, 2}), 0);              // anchor 2 never ranged
        QFile f(s.path);
        QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
        const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(lines.size(), 5);                            // header + 4 RNG lines
        QVERIFY(lines[0].startsWith('#'));
        QCOMPARE(lines[2], QString("RNG,1500,1,,,,8,novalid"));
    }

    void calibRebootRestartsTheClock() {
        QTemporaryDir dir;
        CalibrationRecorder rec(dir.path());
        QVERIFY(rec.start(0, 0, 0, 1.0));
        auto feed = [&](const QString &l) { return rec.addLine(l, parseLine(l)); };
        QVERIFY(!feed("RNG,90000,0,100.0,0,-40,8,ok"));
        QVERIFY(!feed("RNG,500,0,100.0,0,-40,8,ok"));         // board rebooted: t jumps back
        QVERIFY(!feed("RNG,1400,0,100.0,0,-40,8,ok"));        // 0.9 s since the reboot
        QVERIFY(feed("RNG,1500,0,100.0,0,-40,8,ok"));
    }

    void calibCancelDropsTheFile() {
        QTemporaryDir dir;
        CalibrationRecorder rec(dir.path());
        QVERIFY(rec.start(1, 1, 1, 30));
        const QString path = rec.current()->path;
        QVERIFY(QFile::exists(path));
        rec.cancel();
        QVERIFY(!rec.recording());
        QVERIFY(!QFile::exists(path));
        QVERIFY(rec.spots().isEmpty());
        QVERIFY(rec.start(1, 1, 1, 30));                      // stop early, keep the data
        rec.addLine("RNG,1,0,100.0,0,-40,8,ok", parseLine("RNG,1,0,100.0,0,-40,8,ok"));
        rec.finishNow();
        QCOMPARE(rec.spots().size(), 1);
        QCOMPARE(rec.spots().first().number, 2);              // numbers are not reused
    }

    void calibArgsForCalibPy() {
        QTemporaryDir dir;
        CalibrationRecorder rec(dir.path());
        for (double x : {1.0, 4.0}) {
            QVERIFY(rec.start(x, 2.5, 0.75, 1));
            rec.finishNow();
        }
        const QStringList args = rec.calibArgs("/cfg/anchors.json", true);
        QCOMPARE(args.mid(0, 2), QStringList({"-m", "tools.calib"}));
        QCOMPARE(args[2], "@1.000,2.500,0.750=" + rec.spots()[0].path);
        QCOMPARE(args[3], "@4.000,2.500,0.750=" + rec.spots()[1].path);
        QCOMPARE(args.mid(4), QStringList({"--config", "/cfg/anchors.json", "--write"}));
        QVERIFY(!rec.calibArgs("/c", false).contains("--write"));
        rec.removeSpot(0);
        QCOMPARE(rec.spots().size(), 1);
    }

    void calibParsesSigma() {
        const QString out = "sigma_r after correction: 0.35 m  ->  menuconfig \"IPS mobile\" > "
                            "IPS_SIGMA_R_CM = 35\n(dry run: add --write)";
        QCOMPARE(CalibrationRecorder::sigmaCmFromOutput(out), std::optional<int>(35));
        QVERIFY(!CalibrationRecorder::sigmaCmFromOutput("calib: no usable lines"));
    }
};

QTEST_GUILESS_MAIN(CoreTest)
#include "test_core.moc"
