// Colors and labels shared by the views and the side panel.
#pragma once

#include "tracemodel.h"

#include <QColor>
#include <QString>

namespace ips::style {

inline QColor methodColor(const QString &method) {
    if (method == "ftm3d") return QColor("#2563eb");    // blue: primary
    if (method == "fixedz") return QColor("#16a34a");   // green
    if (method == "rssi") return QColor("#ea580c");     // orange: baseline
    if (method == "delta") return QColor("#eab308");    // yellow: integrated changes
    static const char *extra[] = {"#9333ea", "#db2777", "#0891b2", "#a16207"};
    int sum = 0;
    for (QChar c : method) sum += c.unicode();
    return QColor(extra[sum % 4]);
}

inline QString methodLabel(const QString &method) {
    if (method == "ftm3d") return "FTM 3D";
    if (method == "fixedz") return "FTM, fixed z";
    if (method == "rssi") return "RSSI baseline";
    if (method == "delta") return "FTM, integrated changes";
    return method;
}

inline QColor withAlpha(QColor c, int alpha) {
    c.setAlpha(qBound(0, alpha, 255));
    return c;
}

inline const QColor kLinkGood("#16a34a");
inline const QColor kLinkWarn("#d97706");
inline const QColor kLinkBad("#dc2626");
inline const QColor kLinkUnknown("#9ca3af");

inline QColor mobileLinkColor(MobileLink l) {
    switch (l) {
    case MobileLink::Receiving: return kLinkGood;
    case MobileLink::Silent:
    case MobileLink::NotIps: return kLinkWarn;
    case MobileLink::StationBoard:
    case MobileLink::Disconnected: return kLinkBad;
    }
    return kLinkUnknown;
}

inline QString mobileLinkText(MobileLink l) {
    switch (l) {
    case MobileLink::Receiving: return "connected, receiving data";
    case MobileLink::Silent: return "port open, but no data";
    case MobileLink::NotIps: return "receiving text, but no RNG/POS lines";
    case MobileLink::StationBoard: return "this board is a STATION, not the mobile";
    case MobileLink::Disconnected: return "not connected";
    }
    return "?";
}

inline QColor stationLinkColor(StationLink l) {
    switch (l) {
    case StationLink::Linked: return kLinkGood;
    case StationLink::Failing: return kLinkWarn;
    case StationLink::Lost:
    case StationLink::NeverSeen: return kLinkBad;
    case StationLink::Unknown: return kLinkUnknown;
    }
    return kLinkUnknown;
}

inline QString stationLinkText(StationLink l) {
    switch (l) {
    case StationLink::Linked: return "linked";
    case StationLink::Failing: return "failing";
    case StationLink::Lost: return "lost";
    case StationLink::NeverSeen: return "not found";
    case StationLink::Unknown: return "unknown";
    }
    return "?";
}

inline const QColor kAnchorActive("#111827");
inline const QColor kAnchorInactive("#9ca3af");
inline const QColor kRoomFill("#f8fafc");
inline const QColor kRoomEdge("#334155");
inline const QColor kGrid("#e2e8f0");
inline const QColor kText("#334155");
inline const QColor kTruth("#dc2626");

}  // namespace ips::style
