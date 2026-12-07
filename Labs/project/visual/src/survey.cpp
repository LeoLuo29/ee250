#include "survey.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>

namespace ips {

SurveyRecorder::SurveyRecorder(QString dir) : m_dir(std::move(dir)) {}

SurveyRecorder::~SurveyRecorder() { closeFile(); }

bool SurveyRecorder::start(int anchorId, double seconds, QString *error) {
    cancel();
    if (seconds <= 0) {
        if (error) *error = "duration must be positive";
        return false;
    }
    if (!QDir().mkpath(m_dir)) {
        if (error) *error = QString("cannot create %1").arg(m_dir);
        return false;
    }
    const QString path = QDir(m_dir).filePath(QString("anchor%1.csv").arg(anchorId));
    auto file = std::make_unique<QFile>(path);
    if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        if (error) *error = QString("cannot write %1: %2").arg(path, file->errorString());
        return false;
    }
    file->write(QString("# IPS anchor survey: mobile held at anchor %1\n").arg(anchorId).toUtf8());
    file->flush();
    m_files.remove(anchorId);
    m_good.remove(anchorId);
    m_file = std::move(file);
    m_current = anchorId;
    m_durationMs = seconds * 1000.0;
    m_t0.reset();
    m_lastT = 0;
    return true;
}

void SurveyRecorder::closeFile() {
    if (m_file) {
        m_file->close();
        m_file.reset();
    }
}

void SurveyRecorder::cancel() {
    if (m_current < 0) return;
    const QString path = m_file ? m_file->fileName() : QString();
    closeFile();
    if (!path.isEmpty()) QFile::remove(path);
    m_good.remove(m_current);
    m_current = -1;
}

void SurveyRecorder::finishNow() {
    if (m_current < 0) return;
    const QString path = m_file->fileName();
    closeFile();
    m_files.insert(m_current, path);
    m_current = -1;
}

bool SurveyRecorder::addLine(const QString &line, const std::optional<Record> &rec) {
    if (m_current < 0 || !rec) return false;
    const auto *r = std::get_if<RangeRecord>(&*rec);
    if (!r) return false;

    // Duration by the mobile's clock. A reboot (time jumps back) restarts it.
    if (!m_t0 || r->tMs < m_lastT) m_t0 = r->tMs;
    m_lastT = r->tMs;

    m_file->write(cleanLine(line).toUtf8() + '\n');
    m_file->flush();
    if (r->ok()) m_good[m_current][r->anchor] += 1;

    if (r->tMs - *m_t0 >= m_durationMs) {
        finishNow();
        return true;
    }
    return false;
}

double SurveyRecorder::elapsedSeconds() const {
    if (m_current < 0 || !m_t0) return 0;
    return (m_lastT - *m_t0) / 1000.0;
}

double SurveyRecorder::progress() const {
    if (m_current < 0 || m_durationMs <= 0) return 0;
    return std::clamp(elapsedSeconds() * 1000.0 / m_durationMs, 0.0, 1.0);
}

void SurveyRecorder::forget(int anchorId) {
    if (m_current == anchorId) cancel();
    m_files.remove(anchorId);
    m_good.remove(anchorId);
}

void SurveyRecorder::clear() {
    cancel();
    m_files.clear();
    m_good.clear();
}

QStringList SurveyRecorder::surveyArgs(const QHash<int, double> &heights, double contactM,
                                       int origin, int xaxis, const QString &configPath) const {
    QStringList args = {"-m", "tools.survey"};
    for (auto it = m_files.constBegin(); it != m_files.constEnd(); ++it)
        args << QString("--at=%1=%2").arg(it.key()).arg(it.value());
    QList<int> ids = heights.keys();
    std::sort(ids.begin(), ids.end());
    for (int id : ids)
        if (m_files.contains(id))
            args << QString("--z=%1=%2").arg(id).arg(heights.value(id), 0, 'f', 3);
    args << "--contact" << QString::number(contactM, 'f', 3)
         << "--origin" << QString::number(origin) << "--xaxis" << QString::number(xaxis)
         << "--config" << configPath;
    return args;
}

std::optional<SurveyFit> SurveyRecorder::parseOutput(const QString &output, QString *error) {
    static const QString kTag = "SURVEY_JSON ";
    for (const QString &line : output.split('\n')) {
        if (!line.startsWith(kTag)) continue;
        QJsonParseError perr;
        const QJsonDocument doc = QJsonDocument::fromJson(line.mid(kTag.size()).trimmed().toUtf8(), &perr);
        if (perr.error != QJsonParseError::NoError) {
            if (error) *error = QString("bad SURVEY_JSON: %1").arg(perr.errorString());
            return std::nullopt;
        }
        const QJsonObject o = doc.object();
        SurveyFit fit;
        for (const QJsonValue &v : o.value("anchors").toArray()) {
            const QJsonObject a = v.toObject();
            Anchor an;
            an.id = a.value("id").toInt();
            an.x = a.value("x").toDouble();
            an.y = a.value("y").toDouble();
            an.z = a.value("z").toDouble();
            fit.anchors << an;
            fit.offsets.insert(an.id, a.value("offset_m").toDouble());
        }
        const QJsonArray room = o.value("room").toArray();
        if (fit.anchors.isEmpty() || room.size() != 3) {
            if (error) *error = "SURVEY_JSON has no anchors or room";
            return std::nullopt;
        }
        fit.roomX = room[0].toDouble();
        fit.roomY = room[1].toDouble();
        fit.roomZ = room[2].toDouble();
        fit.rmsM = o.value("rms_m").toDouble();
        for (const QJsonValue &w : o.value("warnings").toArray()) fit.warnings << w.toString();
        return fit;
    }
    if (error) *error = "tools/survey.py printed no SURVEY_JSON line";
    return std::nullopt;
}

}  // namespace ips
