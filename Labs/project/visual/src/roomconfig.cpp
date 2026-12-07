#include "roomconfig.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

#include <algorithm>

namespace ips {
namespace {

constexpr double kTol = 1e-6;

bool readNumber(const QJsonObject &o, const char *key, double &out) {
    const QJsonValue v = o.value(QLatin1String(key));
    if (!v.isDouble()) return false;
    out = v.toDouble();
    return true;
}

std::optional<RoomConfig> fail(QString *error, const QString &msg) {
    if (error) *error = msg;
    return std::nullopt;
}

}  // namespace

const Anchor *RoomConfig::anchor(int id) const {
    for (const Anchor &a : anchors)
        if (a.id == id) return &a;
    return nullptr;
}

std::optional<RoomConfig> RoomConfig::fromJson(const QJsonObject &obj, QString *error) {
    RoomConfig cfg;
    const QJsonObject room = obj.value("room").toObject();
    if (!readNumber(room, "x", cfg.sizeX) || !readNumber(room, "y", cfg.sizeY) ||
        !readNumber(room, "z", cfg.sizeZ))
        return fail(error, R"(config needs "room": {"x": .., "y": .., "z": ..} in meters)");
    if (cfg.sizeX <= 0 || cfg.sizeY <= 0 || cfg.sizeZ <= 0)
        return fail(error, "room size must be positive");

    QSet<int> ids;
    const QJsonArray arr = obj.value("anchors").toArray();
    for (qsizetype i = 0; i < arr.size(); ++i) {
        const QJsonObject o = arr[i].toObject();
        Anchor a;
        double id = 0;
        if (!readNumber(o, "id", id) || !readNumber(o, "x", a.x) ||
            !readNumber(o, "y", a.y) || !readNumber(o, "z", a.z))
            return fail(error, QString("anchor #%1 needs numeric id, x, y, z").arg(i));
        a.id = static_cast<int>(id);
        a.bssid = o.value("bssid").toString();
        const struct { const char *name; double v, limit; } checks[] = {
            {"x", a.x, cfg.sizeX}, {"y", a.y, cfg.sizeY}, {"z", a.z, cfg.sizeZ}};
        for (const auto &c : checks) {
            if (c.v < -kTol || c.v > c.limit + kTol)
                return fail(error, QString("anchor %1: %2=%3 is outside the room (0..%4)")
                                       .arg(a.id).arg(c.name).arg(c.v).arg(c.limit));
        }
        if (ids.contains(a.id)) return fail(error, QString("duplicate anchor id %1").arg(a.id));
        ids.insert(a.id);
        cfg.anchors << a;
    }
    std::sort(cfg.anchors.begin(), cfg.anchors.end(),
              [](const Anchor &l, const Anchor &r) { return l.id < r.id; });
    return cfg;
}

bool RoomConfig::save(const QString &path, const QHash<int, double> &offsets,
                      QString *error) const {
    auto failed = [error](const QString &msg) {
        if (error) *error = msg;
        return false;
    };
    if (anchors.isEmpty()) return failed("add at least one anchor");
    if (anchors.size() > 8) return failed("at most 8 anchors (the mobile firmware's limit)");
    for (const Anchor &a : anchors)
        if (a.id < 0 || a.id > 7) return failed(QString("anchor id %1: ids must be 0..7").arg(a.id));

    // Start from the existing file so its other fields survive.
    QJsonObject root;
    if (QFile in(path); in.exists()) {
        if (!in.open(QIODevice::ReadOnly)) return failed(in.errorString());
        QJsonParseError perr;
        const QJsonDocument doc = QJsonDocument::fromJson(in.readAll(), &perr);
        if (perr.error != QJsonParseError::NoError)
            return failed(QString("invalid JSON in %1: %2").arg(path, perr.errorString()));
        root = doc.object();
    }
    QHash<int, QJsonObject> old;
    for (const QJsonValue &v : root.value("anchors").toArray()) {
        const QJsonObject o = v.toObject();
        old.insert(o.value("id").toInt(), o);
    }

    QList<Anchor> sorted = anchors;
    std::sort(sorted.begin(), sorted.end(),
              [](const Anchor &l, const Anchor &r) { return l.id < r.id; });
    QJsonArray arr;
    for (const Anchor &a : sorted) {
        QJsonObject o = old.value(a.id);
        o["id"] = a.id;
        if (!o.contains("bssid")) o["bssid"] = a.bssid;
        o["x"] = a.x;
        o["y"] = a.y;
        o["z"] = a.z;
        if (offsets.contains(a.id))
            o["cal"] = QJsonObject{{"a", 1.0}, {"b_m", -offsets.value(a.id)}};
        arr.append(o);
    }
    root["room"] = QJsonObject{{"x", sizeX}, {"y", sizeY}, {"z", sizeZ}};
    root["anchors"] = arr;
    if (!fromJson(root, error)) return false;   // same checks as loading

    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        return failed(out.errorString());
    out.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    return true;
}

std::optional<RoomConfig> RoomConfig::load(const QString &path, QString *error) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return fail(error, f.errorString());
    QJsonParseError perr;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
    if (perr.error != QJsonParseError::NoError)
        return fail(error, QString("invalid JSON: %1").arg(perr.errorString()));
    return fromJson(doc.object(), error);
}

}  // namespace ips
