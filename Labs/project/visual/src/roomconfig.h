// Room size and anchor coordinates, loaded from config/anchors.json.
#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>

#include <optional>

namespace ips {

struct Anchor {
    int id = 0;
    double x = 0, y = 0, z = 0;   // meters, origin at a floor corner, z up
    QString bssid;
};

struct RoomConfig {
    double sizeX = 0, sizeY = 0, sizeZ = 0;
    QList<Anchor> anchors;        // sorted by id

    const Anchor *anchor(int id) const;

    // Validate and convert; on failure returns nullopt and sets *error.
    static std::optional<RoomConfig> fromJson(const QJsonObject &obj, QString *error);
    static std::optional<RoomConfig> load(const QString &path, QString *error);
};

}  // namespace ips
