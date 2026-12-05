// Records calibration spots for tools/calib.py (engineering prompt, section 8).
//
// The mobile sits still at a measured position (x, y, z). For a set time, by
// the mobile's own clock (so replays at any speed record the same data), every
// RNG line is saved to its own file. tools/calib.py then fits each anchor's
// d_true = a * d_meas + b_m from those files:
//
//   python3 -m tools.calib @x1,y1,z1=spot1.csv @x2,y2,z2=spot2.csv ... [--write]
//
// The fit itself stays in Python/NumPy; this class only collects the data and
// builds the command line. No GUI code, so it is unit-tested.
#pragma once

#include "records.h"

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

#include <memory>
#include <optional>

class QFile;

namespace ips {

struct CalSpot {
    int number = 0;               // 1, 2, 3, ... (not reused after removal)
    double x = 0, y = 0, z = 0;   // mobile antenna position (m)
    QString path;                 // file with this spot's RNG lines
    QMap<int, int> okSamples;     // anchor id -> good ranges recorded

    // Fewest good ranges over the given anchors (0 if one has none).
    int fewestSamples(const QList<int> &anchorIds) const;
    // "@x,y,z=path", one tools/calib.py argument.
    QString calibSpec() const;
};

class CalibrationRecorder {
public:
    static constexpr int kMinSamples = 20;   // tools/calib.py MIN_SAMPLES

    // Spot files go into dir (created on the first recording).
    explicit CalibrationRecorder(QString dir);
    ~CalibrationRecorder();

    QString dir() const { return m_dir; }

    // Start recording a spot for `seconds` of the mobile's time.
    bool start(double x, double y, double z, double seconds, QString *error = nullptr);
    // Stop early and drop the spot being recorded (its file is deleted).
    void cancel();
    // Stop early and keep what was recorded so far.
    void finishNow();

    // Feed every line from the mobile (rec = parseLine(line)). Returns true
    // when this line completed the spot being recorded.
    bool addLine(const QString &line, const std::optional<Record> &rec);

    bool recording() const { return m_current != nullptr; }
    const CalSpot *current() const { return m_current.get(); }
    double progress() const;          // 0..1 of the spot being recorded
    double elapsedSeconds() const;    // mobile time recorded so far

    const QList<CalSpot> &spots() const { return m_spots; }
    void removeSpot(int index);       // forgets it; the file stays on disk
    void clear();

    // Arguments after the Python interpreter: -m tools.calib <specs> --config FILE [--write].
    QStringList calibArgs(const QString &configPath, bool write) const;

    // "... IPS_SIGMA_R_CM = 35" in calib.py's output -> 35.
    static std::optional<int> sigmaCmFromOutput(const QString &output);

private:
    void closeFile();

    QString m_dir;
    QList<CalSpot> m_spots;
    std::unique_ptr<CalSpot> m_current;
    std::unique_ptr<QFile> m_file;
    double m_durationMs = 0;
    std::optional<qint64> m_t0;       // mobile t_ms of the first range in this spot
    qint64 m_lastT = 0;
    int m_nextNumber = 1;
};

}  // namespace ips
