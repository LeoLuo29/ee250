// End-to-end tests of the Anchor setup window, offscreen:
//  - Manual: the table saved into anchors.json loads back the same, keeps the
//    fields the window doesn't edit, and refuses anchors outside the room.
//  - Automatic: simulated recordings with the mobile at each anchor (known
//    layout, per-anchor offsets, clipped close-ups) go through the real
//    tools/survey.py; the table must come back with the true layout.
// The automatic test is skipped if no Python with NumPy is available.
//
// Written with AI assistance (Claude); reviewed and tested by the team.
#include "anchorsetupdialog.h"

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

// True layout (6 x 5 m) and each anchor's offset (reading minus true distance).
const QList<Anchor> kTrue = {{0, 0.0, 0.0, 0.2, {}}, {1, 6.0, 0.0, 2.4, {}},
                             {2, 6.0, 5.0, 0.3, {}}, {3, 0.0, 5.0, 2.3, {}},
                             {4, 3.0, 0.0, 1.2, {}}, {5, 3.0, 5.0, 1.4, {}}};
const QHash<int, double> kOffset = {{0, -2.8}, {1, -0.8}, {2, 0.6}, {3, -2.6}, {4, -0.7}, {5, 0.3}};
constexpr double kContact = 0.05;

QString python() { return qEnvironmentVariable("IPS_PYTHON", "python3"); }

bool pythonHasNumpy() {
    QProcess p;
    p.start(python(), {"-c", "import numpy"});
    return p.waitForFinished(20000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

QJsonObject readJson(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

// The placeholder-style config the team starts from (5 anchors, rssi fields).
QString writeStartConfig(const QString &path) {
    QJsonArray anchors;
    for (int id = 0; id < 5; ++id)
        anchors.append(QJsonObject{{"id", id}, {"bssid", ""}, {"x", 1.0 * id}, {"y", 0.0},
                                   {"z", 0.2}, {"cal", QJsonObject{{"a", 1.0}, {"b_m", 0.0}}},
                                   {"rssi", QJsonObject{{"p0_dbm", -40.0}, {"n", 2.5}}}});
    const QJsonObject root{{"_comment", "keep me"},
                           {"room", QJsonObject{{"x", 5.0}, {"y", 4.0}, {"z", 2.7}}},
                           {"anchors", anchors}};
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return {};
    f.write(QJsonDocument(root).toJson());
    return path;
}

double dist3(const Anchor &a, const Anchor &b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

// ~20 s of the mobile held at `spot`, ranging every anchor in turn.
QStringList spotLines(const Anchor &spot, QRandomGenerator &rng, qint64 &t) {
    QStringList lines;
    for (int round = 0; round < 50; ++round) {
        for (const Anchor &a : kTrue) {
            const double dTrue = a.id == spot.id ? kContact : dist3(spot, a);
            const double v = dTrue + kOffset[a.id] + (rng.generateDouble() - 0.5) * 0.5;
            if (v < 0)
                lines << QString("RNG,%1,%2,,,,0,novalid").arg(t).arg(a.id);
            else
                lines << QString("RNG,%1,%2,%3,0,-40,5,ok").arg(t).arg(a.id)
                             .arg(std::max(15.0, std::round(v * 100)), 0, 'f', 0);
            t += 70;
        }
    }
    return lines;
}

// The true layout the way tools/survey.py reports it: A0 at the origin, A1
// on +x, A2 on the +y side, then shifted so the smallest x and y are 0.
QHash<int, QPointF> expectedFrame() {
    const QPointF o(kTrue[0].x, kTrue[0].y);
    QPointF ux = QPointF(kTrue[1].x, kTrue[1].y) - o;
    ux /= std::hypot(ux.x(), ux.y());
    const QPointF uy(-ux.y(), ux.x());
    QHash<int, QPointF> p;
    for (const Anchor &a : kTrue) {
        const QPointF d = QPointF(a.x, a.y) - o;
        p[a.id] = QPointF(d.x() * ux.x() + d.y() * ux.y(), d.x() * uy.x() + d.y() * uy.y());
    }
    if (p[2].y() < 0)
        for (auto &v : p) v.setY(-v.y());
    double mx = 1e9, my = 1e9;
    for (const auto &v : p) { mx = std::min(mx, v.x()); my = std::min(my, v.y()); }
    for (auto &v : p) v -= QPointF(mx, my);
    return p;
}

}  // namespace

class AnchorSetupGuiTest : public QObject {
    Q_OBJECT

private slots:
    void manualSaveRoundTrip() {
        QTemporaryDir tmp;
        const QString cfg = writeStartConfig(tmp.filePath("anchors.json"));
        auto start = RoomConfig::load(cfg, nullptr);
        QVERIFY(start);
        AnchorSetupDialog dlg(*start, {IPS_PROJECT_ROOT, cfg, python(), tmp.filePath("s")});
        QVERIFY(!dlg.automatic());

        RoomConfig room;
        room.sizeX = 6.0; room.sizeY = 5.0; room.sizeZ = 2.7;
        room.anchors = kTrue;
        dlg.setTableRoom(room);
        QSignalSpy saved(&dlg, &AnchorSetupDialog::saved);
        QString error;
        QVERIFY2(dlg.save(&error), qPrintable(error));
        QCOMPARE(saved.count(), 1);

        auto back = RoomConfig::load(cfg, &error);
        QVERIFY2(back, qPrintable(error));
        QCOMPARE(back->anchors.size(), 6);
        for (int i = 0; i < 6; ++i) {
            QCOMPARE(back->anchors[i].id, kTrue[i].id);
            QCOMPARE(back->anchors[i].x, kTrue[i].x);
            QCOMPARE(back->anchors[i].z, kTrue[i].z);
        }
        const QJsonObject json = readJson(cfg);
        QCOMPARE(json.value("_comment").toString(), QString("keep me"));
        const QJsonArray arr = json.value("anchors").toArray();
        QVERIFY(arr[0].toObject().contains("rssi"));                 // kept
        QCOMPARE(arr[5].toObject().value("bssid").toString(), QString());   // new anchor
        QCOMPARE(arr[0].toObject().value("cal").toObject().value("b_m").toDouble(), 0.0);
    }

    void manualSaveRejectsAnchorOutsideRoom() {
        QTemporaryDir tmp;
        const QString cfg = writeStartConfig(tmp.filePath("anchors.json"));
        const QByteArray before = [&] { QFile f(cfg); f.open(QIODevice::ReadOnly); return f.readAll(); }();
        auto start = RoomConfig::load(cfg, nullptr);
        AnchorSetupDialog dlg(*start, {IPS_PROJECT_ROOT, cfg, python(), tmp.filePath("s")});
        RoomConfig room = *start;
        room.anchors[1].x = 9.0;   // room is 5 m
        dlg.setTableRoom(room);
        QString error;
        QVERIFY(!dlg.save(&error));
        QVERIFY(error.contains("outside the room"));
        QFile f(cfg);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), before);                               // untouched
    }

    void automaticSurveyFillsTableAndSaves() {
        if (!pythonHasNumpy()) QSKIP("no Python with NumPy (set IPS_PYTHON)");
        QTemporaryDir tmp;
        const QString cfg = writeStartConfig(tmp.filePath("anchors.json"));
        auto start = RoomConfig::load(cfg, nullptr);
        AnchorSetupDialog dlg(*start, {IPS_PROJECT_ROOT, cfg, python(), tmp.filePath("s")});
        dlg.setAutomatic(true);

        // Heights typed in; x, y unknown (zeros).
        RoomConfig typed;
        typed.sizeX = 5.0; typed.sizeY = 4.0; typed.sizeZ = 2.7;
        for (Anchor a : kTrue) { a.x = 0; a.y = 0; typed.anchors << a; }
        dlg.setTableRoom(typed);

        QRandomGenerator rng(7);
        qint64 t = 1000;
        for (const Anchor &spot : kTrue) {
            QVERIFY(dlg.recordAt(spot.id));
            for (const QString &line : spotLines(spot, rng, t)) {
                dlg.addLine(line, parseLine(line));
                if (!dlg.recorder().recording()) break;
            }
            QVERIFY2(!dlg.recorder().recording(), "spot did not finish");
            t += 5000;   // walking to the next anchor
        }
        QCOMPARE(dlg.recorder().recorded().size(), 6);

        QSignalSpy done(&dlg, &AnchorSetupDialog::surveyFinished);
        dlg.computeSurvey();
        QVERIFY(done.wait(60000));
        QVERIFY2(done.first().first().toBool(), qPrintable(dlg.output()));

        const QHash<int, QPointF> expected = expectedFrame();
        const RoomConfig got = dlg.tableRoom();
        for (const Anchor &a : got.anchors) {
            const double err = std::hypot(a.x - expected[a.id].x(), a.y - expected[a.id].y());
            QVERIFY2(err < 0.4, qPrintable(QString("A%1 off by %2 m").arg(a.id).arg(err)));
            QVERIFY2(std::abs(dlg.offsets().value(a.id) - kOffset[a.id]) < 0.25,
                     qPrintable(QString("A%1 offset %2").arg(a.id).arg(dlg.offsets().value(a.id))));
        }

        QString error;
        QVERIFY2(dlg.save(&error), qPrintable(error));
        const QJsonArray arr = readJson(cfg).value("anchors").toArray();
        QCOMPARE(arr.size(), 6);
        for (const QJsonValue &v : arr) {
            const QJsonObject o = v.toObject();
            const double bm = o.value("cal").toObject().value("b_m").toDouble();
            QVERIFY(std::abs(bm + kOffset[o.value("id").toInt()]) < 0.25);   // b_m = -offset
        }
        QVERIFY(RoomConfig::load(cfg, &error));
    }
};

QTEST_MAIN(AnchorSetupGuiTest)
#include "test_anchor_setup_gui.moc"
