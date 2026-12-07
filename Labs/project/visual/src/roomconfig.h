// Room size and anchor coordinates, loaded from config/anchors.json.
#pragma once

#include <QHash>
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

    // Writes the room size and anchor positions into the anchors.json at path
    // (Anchor setup window). The file's anchors become exactly this->anchors;
    // fields not edited here (bssid, rssi, cal, "_comment", ...) are kept for
    // anchors that already had them. offsets (anchor id -> reading minus true
    // distance, from the automatic survey) are saved as cal {a: 1, b_m: -offset}.
    // Validates first (same rules as loading, plus ids 0..7 and at most 8
    // anchors for the firmware); nothing is written on error.
    bool save(const QString &path, const QHash<int, double> &offsets, QString *error) const;
};

}  // namespace ips
