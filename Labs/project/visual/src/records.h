// Parser for the mobile ESP32's serial output (engineering prompt, section 5.3).
//
// Machine-readable lines (comma-separated, no spaces):
//   RNG,<t_ms>,<anchor_id>,<dist_cm>,<rtt_ps>,<rssi>,<frames>,<status>
//   POS,<t_ms>,<method>,<x>,<y>,<z>,<sx>,<sy>,<sz>,<residual_m>,<n>,<flags>
//
// - t_ms is the mobile's uptime in milliseconds.
// - A number may be empty or "nan" when unknown (e.g. z under BAD_GEOMETRY).
// - flags is a "|"-separated list such as "BAD_GEOMETRY|Z_CLAMPED", or empty.
// Any other line (ESP_LOG output, the human-readable "POS  x= ..." line,
// "#" comments in log files) is ignored: parseLine() returns std::nullopt.
//
// Output-rate control (mobile_main.c): the visualizer sends
//   RATE,<4..40>    MODE,measured|predicted    DELTA,RESET    CFG?
// and the mobile answers every one with its current settings:
//   CFG,<rate_hz>,<measured|predicted>
//
// tools/ips_serial.py implements the same format for the Python scripts.
#pragma once

#include <QString>
#include <QStringList>

#include <optional>
#include <variant>

namespace ips {

inline const QStringList kKnownMethods = {"ftm3d", "fixedz", "rssi", "delta"};

struct RangeRecord {
    qint64 tMs = 0;
    int anchor = 0;
    std::optional<double> distCm;
    std::optional<qint64> rttPs;
    std::optional<int> rssi;
    std::optional<int> frames;
    QString status;

    bool ok() const { return status.compare("ok", Qt::CaseInsensitive) == 0 && distCm.has_value(); }
    bool operator==(const RangeRecord &) const = default;
};

struct PosRecord {
    qint64 tMs = 0;
    QString method;
    std::optional<double> x, y, z;
    std::optional<double> sx, sy, sz;
    std::optional<double> residualM;
    std::optional<int> nAnchors;
    QStringList flags;

    bool hasXY() const { return x.has_value() && y.has_value(); }
    bool operator==(const PosRecord &) const = default;
};

using Record = std::variant<RangeRecord, PosRecord>;

inline constexpr int kRateMinHz = 4;
inline constexpr int kRateMaxHz = 40;
inline const QString kModeMeasured = QStringLiteral("measured");
inline const QString kModePredicted = QStringLiteral("predicted");
inline const QString kConfigQuery = QStringLiteral("CFG?");

struct MobileConfig {
    int rateHz = 0;
    QString mode;   // kModeMeasured or kModePredicted
    bool operator==(const MobileConfig &) const = default;
};

// "CFG,20,predicted" -> {20, "predicted"}; std::nullopt for anything else.
std::optional<MobileConfig> parseConfigLine(const QString &raw);

// Commands for the mobile (send each followed by a newline).
QString rateCommand(int hz);
QString modeCommand(const QString &mode);
// Puts the delta method (the yellow trace) back at its start point.
inline const QString kDeltaResetCommand = QStringLiteral("DELTA,RESET");

// Strip ANSI color codes, NULs and surrounding whitespace / CR.
QString cleanLine(const QString &raw);

// Parse one serial line; std::nullopt for anything that isn't a valid RNG/POS line.
std::optional<Record> parseLine(const QString &raw);

// Inverse of parseLine (used by the tests).
QString formatRecord(const Record &rec);

}  // namespace ips
