// Where serial lines come from: the real board or a recorded log file.
// Every source emits raw text lines through lineReceived(), so the window
// treats live data and replays identically.
#pragma once

#include "roomconfig.h"

#include <QElapsedTimer>
#include <QObject>
#include <QSerialPort>
#include <QSerialPortInfo>
#include <QStringList>
#include <QTimer>

#include <optional>
#include <vector>

namespace ips {

class LineSource : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    virtual void start() = 0;
    virtual void stop() {}
    virtual bool connected() const = 0;   // serial port open / log loaded
    // Sends one line (a newline is added) to the board; false if this source
    // can't send (a replay) or isn't connected.
    virtual bool sendLine(const QString &line) { Q_UNUSED(line); return false; }
    QString description() const { return m_description; }

signals:
    void lineReceived(const QString &line);
    void statusChanged(const QString &status);

protected:
    QString m_description;
};

// ---------------------------------------------------------------------------

class SerialSource : public LineSource {
    Q_OBJECT
public:
    SerialSource(QString port, int baud, QObject *parent = nullptr);
    void start() override;
    void stop() override;
    bool connected() const override { return m_serial.isOpen(); }
    bool sendLine(const QString &line) override;
    QString openPort() const { return m_serial.isOpen() ? m_serial.portName() : QString(); }

    // Ports worth showing (on macOS, /dev/cu.* only; /dev/tty.* blocks on open).
    static QList<QSerialPortInfo> usablePorts();
    static QString describePort(const QSerialPortInfo &info);
    // "auto": first port whose USB vendor looks like an ESP32 board.
    static QString resolvePort(const QString &wanted);

private:
    void tryOpen();
    void onReadyRead();
    void onError(QSerialPort::SerialPortError error);

    QString m_wanted;
    int m_baud;
    QByteArray m_buf;
    QSerialPort m_serial;
    QTimer m_retry;
};

// ---------------------------------------------------------------------------

class ReplaySource : public LineSource {
    Q_OBJECT
public:
    ReplaySource(const QString &path, double speed, QObject *parent = nullptr);
    bool loaded() const { return m_loaded; }
    QString errorString() const { return m_error; }

    void start() override;
    void stop() override;
    bool connected() const override { return m_loaded; }
    void setPaused(bool paused);
    bool paused() const { return m_paused; }
    void setSpeed(double speed);
    double speed() const { return m_speed; }
    void seek(double fraction);

signals:
    void progressChanged(double fraction);
    void resetRequested();   // the window clears its state (after a seek)

private:
    void tick();
    std::optional<qint64> nextTime(qsizetype from) const;

    QString m_path;
    bool m_loaded = false;
    QString m_error;
    QStringList m_lines;
    std::vector<std::optional<qint64>> m_times;
    double m_speed;
    bool m_paused = false;
    qsizetype m_idx = 0;
    std::optional<double> m_vt;       // virtual device clock (ms)
    std::optional<qint64> m_lastT;    // last emitted t_ms
    QElapsedTimer m_wall;
    qint64 m_lastWallMs = 0;
    QTimer m_timer;
};

}  // namespace ips
