// Automatic anchor survey, data side (Anchor setup window, Automatic mode).
//
// The mobile is held right next to one anchor at a time. For a set time, by
// the mobile's own clock, every RNG line is saved to <dir>/anchor<ID>.csv.
// tools/survey.py then finds the anchor positions and each anchor's range
// offset from those files:
//
//   python3 -m tools.survey --at 0=anchor0.csv --at 1=anchor1.csv ... --z 0=0.2 ...
//
// The math stays in Python/NumPy; this class only records and builds the
// command line, and parses the result. No GUI code, so it is unit-tested.
//
// Written with AI assistance (Claude); reviewed and tested by the team.
#pragma once

#include "records.h"
#include "roomconfig.h"

#include <QHash>
#include <QMap>
#include <QString>
#include <QStringList>

#include <memory>
#include <optional>

class QFile;

namespace ips {

// tools/survey.py's answer.
struct SurveyFit {
    QList<Anchor> anchors;        // id, x, y, z
    QHash<int, double> offsets;   // anchor id -> reading minus true distance (m)
    double roomX = 0, roomY = 0, roomZ = 0;
    double rmsM = 0;              // how well the anchor-to-anchor distances fit
    QStringList warnings;
};

class SurveyRecorder {
public:
    static constexpr int kMinSamples = 8;   // tools/survey.py MIN_SAMPLES

    explicit SurveyRecorder(QString dir);
    ~SurveyRecorder();

    QString dir() const { return m_dir; }

    // Start recording with the mobile held at anchorId, for `seconds` of the
    // mobile's time. Recording the same anchor again replaces its file.
    bool start(int anchorId, double seconds, QString *error = nullptr);
    void cancel();      // stop and drop the recording in progress
    void finishNow();   // stop early, keep what was recorded

    // Feed every line from the mobile. Returns true when this line finished
    // the recording in progress.
    bool addLine(const QString &line, const std::optional<Record> &rec);

    bool recording() const { return m_current >= 0; }
    int currentAnchor() const { return m_current; }
    double progress() const;          // 0..1
    double elapsedSeconds() const;

    bool has(int anchorId) const { return m_files.contains(anchorId); }
    QList<int> recorded() const { return m_files.keys(); }
    void forget(int anchorId);
    void clear();
    // Good ranges recorded at anchorId, per target anchor (in progress or done).
    QMap<int, int> goodRanges(int anchorId) const { return m_good.value(anchorId); }

    // Arguments after the Python interpreter: -m tools.survey ... --config FILE.
    QStringList surveyArgs(const QHash<int, double> &heights, double contactM, int origin,
                           int xaxis, const QString &configPath) const;

    // Parses the "SURVEY_JSON {...}" line of tools/survey.py's output.
    static std::optional<SurveyFit> parseOutput(const QString &output, QString *error = nullptr);

private:
    void closeFile();

    QString m_dir;
    QMap<int, QString> m_files;              // anchor id -> finished recording
    QHash<int, QMap<int, int>> m_good;       // anchor id -> target id -> good ranges
    int m_current = -1;
    std::unique_ptr<QFile> m_file;
    double m_durationMs = 0;
    std::optional<qint64> m_t0;
    qint64 m_lastT = 0;
};

}  // namespace ips
