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
