#include "records.h"

#include <QRegularExpression>

#include <cmath>

namespace ips {
namespace {

constexpr int kRngFields = 8;
constexpr int kPosFields = 12;

bool isMissing(const QString &s) {
    const QString t = s.trimmed().toLower();
    return t.isEmpty() || t == "nan" || t == "-" || t == "none" || t == "null";
}

// Each helper returns false when the text is present but not a valid number,
// which makes the whole line invalid.
bool optDouble(const QString &s, std::optional<double> &out) {
    if (isMissing(s)) { out.reset(); return true; }
    bool ok = false;
    const double v = s.trimmed().toDouble(&ok);
    if (!ok) return false;
    if (std::isnan(v) || std::isinf(v)) out.reset(); else out = v;
    return true;
}

template <typename Int>
bool optInt(const QString &s, std::optional<Int> &out) {
    if (isMissing(s)) { out.reset(); return true; }
    bool ok = false;
    const qint64 v = s.trimmed().toLongLong(&ok);
    if (!ok) return false;
    out = static_cast<Int>(v);
    return true;
}

bool reqInt(const QString &s, qint64 &out) {
    bool ok = false;
    out = s.trimmed().toLongLong(&ok);
    return ok;
}

std::optional<Record> parseRng(const QStringList &p) {
    if (p.size() != kRngFields) return std::nullopt;
    RangeRecord r;
    qint64 anchor = 0;
    if (!reqInt(p[1], r.tMs) || !reqInt(p[2], anchor)) return std::nullopt;
    r.anchor = static_cast<int>(anchor);
    if (!optDouble(p[3], r.distCm) || !optInt(p[4], r.rttPs) ||
        !optInt(p[5], r.rssi) || !optInt(p[6], r.frames))
        return std::nullopt;
    r.status = p[7].trimmed().isEmpty() ? QStringLiteral("unknown") : p[7].trimmed();
    return r;
}

std::optional<Record> parsePos(const QStringList &p) {
    if (p.size() != kPosFields) return std::nullopt;
    PosRecord r;
    if (!reqInt(p[1], r.tMs)) return std::nullopt;
    r.method = p[2].trimmed();
    if (r.method.isEmpty()) return std::nullopt;
    if (!optDouble(p[3], r.x) || !optDouble(p[4], r.y) || !optDouble(p[5], r.z) ||
        !optDouble(p[6], r.sx) || !optDouble(p[7], r.sy) || !optDouble(p[8], r.sz) ||
        !optDouble(p[9], r.residualM) || !optInt(p[10], r.nAnchors))
        return std::nullopt;
    for (const QString &f : p[11].split('|')) {
        if (!f.trimmed().isEmpty()) r.flags << f.trimmed();
    }
    return r;
}

QString fmt(const std::optional<double> &v, int digits = 3) {
    return v ? QString::number(*v, 'f', digits) : QString();
}

template <typename Int>
QString fmtInt(const std::optional<Int> &v) {
    return v ? QString::number(*v) : QString();
}

}  // namespace

QString cleanLine(const QString &raw) {
    static const QRegularExpression ansi(QStringLiteral("\x1b\\[[0-9;]*[A-Za-z]"));
    QString s = raw;
    s.remove(ansi);
    s.remove(QChar(0));
    return s.trimmed();
}

std::optional<Record> parseLine(const QString &raw) {
    const QString line = cleanLine(raw);
    if (line.startsWith(QLatin1String("RNG,"))) return parseRng(line.split(','));
    if (line.startsWith(QLatin1String("POS,"))) return parsePos(line.split(','));
    return std::nullopt;
}

std::optional<MobileConfig> parseConfigLine(const QString &raw) {
    const QString line = cleanLine(raw);
    if (!line.startsWith(QLatin1String("CFG,"))) return std::nullopt;
    const QStringList p = line.split(',');
    if (p.size() != 3) return std::nullopt;
    bool ok = false;
    const int hz = p[1].trimmed().toInt(&ok);
    const QString mode = p[2].trimmed().toLower();
    if (!ok || hz < kRateMinHz || hz > kRateMaxHz) return std::nullopt;
    if (mode != kModeMeasured && mode != kModePredicted) return std::nullopt;
    return MobileConfig{hz, mode};
}

QString rateCommand(int hz) { return QStringLiteral("RATE,%1").arg(hz); }

QString modeCommand(const QString &mode) { return QStringLiteral("MODE,%1").arg(mode); }

QString formatRecord(const Record &rec) {
    if (const auto *r = std::get_if<RangeRecord>(&rec)) {
        return QStringLiteral("RNG,%1,%2,%3,%4,%5,%6,%7")
            .arg(r->tMs).arg(r->anchor).arg(fmt(r->distCm, 1), fmtInt(r->rttPs),
                                             fmtInt(r->rssi), fmtInt(r->frames), r->status);
    }
    const auto &p = std::get<PosRecord>(rec);
    return QStringLiteral("POS,%1,%2,%3,%4,%5,%6,%7,%8,%9,%10,%11")
        .arg(QString::number(p.tMs), p.method, fmt(p.x), fmt(p.y), fmt(p.z), fmt(p.sx),
             fmt(p.sy), fmt(p.sz), fmt(p.residualM))
        .arg(fmtInt(p.nAnchors), p.flags.join('|'));
}

}  // namespace ips
