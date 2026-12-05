#include "calibration.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>

#include <algorithm>
#include <climits>

namespace ips {

namespace {

QString num(double v) { return QString::number(v, 'f', 3); }

}  // namespace

int CalSpot::fewestSamples(const QList<int> &anchorIds) const {
    if (anchorIds.isEmpty()) return 0;
    int fewest = INT_MAX;
    for (int id : anchorIds) fewest = std::min(fewest, okSamples.value(id, 0));
    return fewest;
}

QString CalSpot::calibSpec() const {
    return QString("@%1,%2,%3=%4").arg(num(x), num(y), num(z), path);
}

CalibrationRecorder::CalibrationRecorder(QString dir) : m_dir(std::move(dir)) {}

CalibrationRecorder::~CalibrationRecorder() { closeFile(); }

bool CalibrationRecorder::start(double x, double y, double z, double seconds, QString *error) {
    cancel();
    if (seconds <= 0) {
        if (error) *error = "duration must be positive";
        return false;
    }
    if (!QDir().mkpath(m_dir)) {
        if (error) *error = QString("cannot create %1").arg(m_dir);
        return false;
    }
    auto spot = std::make_unique<CalSpot>();
    spot->number = m_nextNumber;
    spot->x = x;
    spot->y = y;
    spot->z = z;
    spot->path = QDir(m_dir).filePath(QString("spot%1_%2_%3_%4.csv")
                                          .arg(spot->number)
                                          .arg(x, 0, 'f', 2)
                                          .arg(y, 0, 'f', 2)
                                          .arg(z, 0, 'f', 2));
    auto file = std::make_unique<QFile>(spot->path);
    if (!file->open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (error) *error = QString("cannot write %1: %2").arg(spot->path, file->errorString());
        return false;
    }
    file->write(QString("# IPS calibration spot %1: mobile at %2,%3,%4 m\n")
                    .arg(spot->number).arg(num(x), num(y), num(z)).toUtf8());
    file->flush();
    ++m_nextNumber;
    m_current = std::move(spot);
    m_file = std::move(file);
    m_durationMs = seconds * 1000.0;
    m_t0.reset();
    m_lastT = 0;
    return true;
}

void CalibrationRecorder::closeFile() {
    if (m_file) {
        m_file->close();
        m_file.reset();
    }
}

void CalibrationRecorder::cancel() {
    if (!m_current) return;
    const QString path = m_current->path;
    closeFile();
    m_current.reset();
    QFile::remove(path);
}

void CalibrationRecorder::finishNow() {
    if (!m_current) return;
    closeFile();
    m_spots << *m_current;
    m_current.reset();
}

bool CalibrationRecorder::addLine(const QString &line, const std::optional<Record> &rec) {
    if (!m_current || !rec) return false;
    const auto *r = std::get_if<RangeRecord>(&*rec);
    if (!r) return false;

    // Duration by the mobile's clock. A reboot (time jumps back) restarts it.
    if (!m_t0 || r->tMs < m_lastT) m_t0 = r->tMs;
    m_lastT = r->tMs;

    m_file->write(cleanLine(line).toUtf8() + '\n');
    m_file->flush();
    if (r->ok()) m_current->okSamples[r->anchor] += 1;

    if (r->tMs - *m_t0 >= m_durationMs) {
        finishNow();
        return true;
    }
    return false;
}

double CalibrationRecorder::elapsedSeconds() const {
    if (!m_current || !m_t0) return 0;
    return (m_lastT - *m_t0) / 1000.0;
}

double CalibrationRecorder::progress() const {
    if (!m_current || m_durationMs <= 0) return 0;
    return std::clamp(elapsedSeconds() * 1000.0 / m_durationMs, 0.0, 1.0);
}

void CalibrationRecorder::removeSpot(int index) {
    if (index >= 0 && index < m_spots.size()) m_spots.removeAt(index);
}

void CalibrationRecorder::clear() {
    cancel();
    m_spots.clear();
}

QStringList CalibrationRecorder::calibArgs(const QString &configPath, bool write) const {
    QStringList args = {"-m", "tools.calib"};
    for (const CalSpot &s : m_spots) args << s.calibSpec();
    args << "--config" << configPath;
    if (write) args << "--write";
    return args;
}

std::optional<int> CalibrationRecorder::sigmaCmFromOutput(const QString &output) {
    static const QRegularExpression re(R"(IPS_SIGMA_R_CM\s*=\s*(\d+))");
    const auto m = re.match(output);
    if (!m.hasMatch()) return std::nullopt;
    return m.captured(1).toInt();
}

}  // namespace ips
