#include "tracemodel.h"

#include <QSet>

#include <algorithm>

namespace ips {
namespace {
constexpr size_t kMaxTrailPoints = 5000;
constexpr size_t kMaxPosEvents = 2000;
constexpr qint64 kResetJumpMs = 1000;   // device time going back = reboot / replay restart
}  // namespace

TraceModel::TraceModel(double trailSeconds, LinkThresholds thresholds)
    : m_trailS(trailSeconds), m_thr(thresholds) {}

void TraceModel::noteLine(const QString &line, double hostTime) {
    if (line.isEmpty()) return;
    m_lastLineHost = hostTime;
    if (line.startsWith(QLatin1String("ANCHOR,")) || line.startsWith(QLatin1String("HB,")))
        m_lastStationHost = hostTime;
}

void TraceModel::add(const Record &rec, double hostTime) {
    m_lastRecordHost = hostTime;
    if (const auto *r = std::get_if<RangeRecord>(&rec)) addRange(*r, hostTime);
    else addPos(std::get<PosRecord>(rec), hostTime);
}

void TraceModel::addRange(const RangeRecord &r, double hostTime) {
    std::optional<double> lastOk;
    if (r.ok()) lastOk = hostTime;
    else if (auto it = m_ranges.constFind(r.anchor); it != m_ranges.cend()) lastOk = it->lastOkHostTime;
    m_ranges[r.anchor] = RangeEntry{r, hostTime, lastOk};
}

void TraceModel::addPos(const PosRecord &p, double hostTime) {
    auto &trail = m_trails[p.method];
    if (!trail.empty() && p.tMs < trail.back().tMs - kResetJumpMs) trail.clear();
    m_latest[p.method] = p;
    if (p.hasXY()) {
        trail.push_back(p);
        if (trail.size() > kMaxTrailPoints) trail.pop_front();
    }
    prune(trail, p.tMs);
    m_posEvents.emplace_back(hostTime, p.tMs);
    if (m_posEvents.size() > kMaxPosEvents) m_posEvents.pop_front();
}

void TraceModel::prune(std::deque<PosRecord> &trail, qint64 nowMs) const {
    const double cutoff = static_cast<double>(nowMs) - m_trailS * 1000.0;
    while (!trail.empty() && static_cast<double>(trail.front().tMs) < cutoff) trail.pop_front();
}

void TraceModel::setTrailSeconds(double seconds) {
    m_trailS = seconds;
    for (auto it = m_trails.begin(); it != m_trails.end(); ++it) {
        if (auto l = m_latest.constFind(it.key()); l != m_latest.cend()) prune(it.value(), l->tMs);
    }
}

void TraceModel::clear() {
    m_trails.clear();
    m_latest.clear();
    m_ranges.clear();
    m_posEvents.clear();
    m_lastLineHost.reset();
    m_lastRecordHost.reset();
    m_lastStationHost.reset();
}

void TraceModel::clearTrails() {
    for (auto &t : m_trails) t.clear();
}

void TraceModel::clearTrail(const QString &method) {
    if (auto it = m_trails.find(method); it != m_trails.end()) it->clear();
}

QStringList TraceModel::methods() const {
    QStringList out;
    for (const QString &m : kKnownMethods)
        if (m_latest.contains(m)) out << m;
    QStringList others;
    for (auto it = m_latest.cbegin(); it != m_latest.cend(); ++it)
        if (!kKnownMethods.contains(it.key())) others << it.key();
    others.sort();
    return out + others;
}

std::vector<PosRecord> TraceModel::trail(const QString &method) const {
    const auto it = m_trails.constFind(method);
    if (it == m_trails.cend()) return {};
    return {it->begin(), it->end()};
}

std::optional<PosRecord> TraceModel::latest(const QString &method) const {
    const auto it = m_latest.constFind(method);
    if (it == m_latest.cend()) return std::nullopt;
    return *it;
}

std::optional<qint64> TraceModel::latestTMs() const {
    std::optional<qint64> best;
    for (const PosRecord &p : m_latest)
        if (!best || p.tMs > *best) best = p.tMs;
    return best;
}

bool TraceModel::anchorActive(int anchorId, double hostNow) const {
    const auto it = m_ranges.constFind(anchorId);
    return it != m_ranges.cend() && it->lastOkHostTime &&
           hostNow - *it->lastOkHostTime <= m_thr.stationLinkedS;
}

MobileLink TraceModel::mobileLink(double hostNow) const {
    auto recent = [&](const std::optional<double> &t) {
        return t && hostNow - *t <= m_thr.mobileSilentS;
    };
    if (!m_sourceConnected) return MobileLink::Disconnected;
    if (!recent(m_lastLineHost)) return MobileLink::Silent;
    if (recent(m_lastRecordHost)) return MobileLink::Receiving;
    if (recent(m_lastStationHost)) return MobileLink::StationBoard;
    return MobileLink::NotIps;
}

StationLink TraceModel::stationLink(int anchorId, double hostNow) const {
    if (mobileLink(hostNow) != MobileLink::Receiving) return StationLink::Unknown;
    const auto it = m_ranges.constFind(anchorId);
    if (it == m_ranges.cend()) return StationLink::NeverSeen;
    if (it->lastOkHostTime && hostNow - *it->lastOkHostTime <= m_thr.stationLinkedS)
        return StationLink::Linked;
    if (hostNow - it->hostTime <= m_thr.stationLostS) return StationLink::Failing;
    return StationLink::Lost;
}

double TraceModel::updateRateHz(double hostNow, double windowS) const {
    QSet<qint64> recent;   // distinct device timestamps = distinct position updates
    for (const auto &[h, t] : m_posEvents)
        if (hostNow - h <= windowS) recent.insert(t);
    return recent.size() / windowS;
}

}  // namespace ips
