// State behind the visualizer: trails, latest positions, latest ranges.
//
// Two clocks:
// - device time (t_ms from the mobile) orders and ages the trail;
// - host time (seconds, from the laptop) says how fresh a range is.
#pragma once

#include "records.h"

#include <QElapsedTimer>
#include <QHash>
#include <QMap>

#include <deque>
#include <optional>
#include <utility>
#include <vector>

namespace ips {

// Monotonic host clock in seconds, shared by everything that ages ranges.
inline double hostNowSeconds() {
    static QElapsedTimer clock = [] { QElapsedTimer t; t.start(); return t; }();
    return clock.nsecsElapsed() / 1e9;
}

// Link to the mobile, as seen through its serial port.
enum class MobileLink {
    Disconnected,   // no serial port open
    Silent,         // port open, but nothing received for a while
    NotIps,         // receiving text, but no RNG/POS lines (wrong firmware / baud?)
    StationBoard,   // receiving ANCHOR/HB lines: this board is a station, not the mobile
    Receiving,      // receiving RNG/POS lines
};

// Link between the mobile and one station (anchor), judged from the mobile's ranges.
enum class StationLink {
    Unknown,     // can't tell: the mobile isn't sending data
    NeverSeen,   // mobile is running but has never reported a range to this station
    Linked,      // a good FTM range recently
    Failing,     // the mobile tries, but recent FTM sessions to it fail
    Lost,        // no range at all for a while
};

struct LinkThresholds {
    double stationLinkedS = 2.0;   // a good range within this = Linked
    double stationLostS = 5.0;     // no range at all within this = Lost
    double mobileSilentS = 3.0;    // no line within this = Silent
};

struct RangeEntry {
    RangeRecord record;
    double hostTime = 0;
    std::optional<double> lastOkHostTime;
};

class TraceModel {
public:
    explicit TraceModel(double trailSeconds = 30.0, LinkThresholds thresholds = {});

    // Every raw serial line (parsed or not) goes through noteLine; parsed
    // records then also go through add().
    void noteLine(const QString &cleanedLine, double hostTime);
    void add(const Record &rec, double hostTime);
    void setSourceConnected(bool connected) { m_sourceConnected = connected; }
    void setTrailSeconds(double seconds);
    double trailSeconds() const { return m_trailS; }
    void clear();          // everything (replay seek)
    void clearTrails();    // only the drawn traces
    void clearTrail(const QString &method);   // one method's drawn trace

    QStringList methods() const;   // known methods first, then others
    std::vector<PosRecord> trail(const QString &method) const;
    std::optional<PosRecord> latest(const QString &method) const;
    std::optional<qint64> latestTMs() const;
    QMap<int, RangeEntry> ranges() const { return m_ranges; }
    bool anchorActive(int anchorId, double hostNow) const;   // == Linked
    MobileLink mobileLink(double hostNow) const;
    StationLink stationLink(int anchorId, double hostNow) const;
    std::optional<double> lastLineHostTime() const { return m_lastLineHost; }
    const LinkThresholds &thresholds() const { return m_thr; }
    double updateRateHz(double hostNow, double windowS = 5.0) const;

private:
    void addRange(const RangeRecord &r, double hostTime);
    void addPos(const PosRecord &p, double hostTime);
    void prune(std::deque<PosRecord> &trail, qint64 nowMs) const;

    double m_trailS;
    LinkThresholds m_thr;
    bool m_sourceConnected = false;
    std::optional<double> m_lastLineHost;      // any line
    std::optional<double> m_lastRecordHost;    // RNG/POS line
    std::optional<double> m_lastStationHost;   // ANCHOR/HB line (a station's own output)
    QHash<QString, std::deque<PosRecord>> m_trails;
    QHash<QString, PosRecord> m_latest;
    QMap<int, RangeEntry> m_ranges;
    std::deque<std::pair<double, qint64>> m_posEvents;   // (host time, device t_ms)
};

}  // namespace ips
