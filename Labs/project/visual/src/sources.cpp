#include "sources.h"

#include "records.h"

#include <QFile>
#include <QFileInfo>
#include <QTextStream>

#include <algorithm>

namespace ips {

namespace {

// USB vendor IDs of chips found on ESP32-S3 dev boards.
struct KnownVid { quint16 vid; const char *name; };
constexpr KnownVid kEspVids[] = {
    {0x303A, "Espressif native USB"},
    {0x10C4, "Silicon Labs CP210x"},
    {0x1A86, "WCH CH34x"},
    {0x0403, "FTDI"},
};

const char *vidName(const QSerialPortInfo &info) {
    if (!info.hasVendorIdentifier()) return nullptr;
    for (const auto &k : kEspVids)
        if (k.vid == info.vendorIdentifier()) return k.name;
    return nullptr;
}

constexpr qsizetype kMaxLineBytes = 64 * 1024;

}  // namespace

// ===========================================================================
// SerialSource
// ===========================================================================

SerialSource::SerialSource(QString port, int baud, QObject *parent)
    : LineSource(parent), m_wanted(std::move(port)), m_baud(baud) {
    m_description = QString("serial %1 @ %2").arg(m_wanted).arg(m_baud);
    connect(&m_serial, &QSerialPort::readyRead, this, &SerialSource::onReadyRead);
    connect(&m_serial, &QSerialPort::errorOccurred, this, &SerialSource::onError);
    m_retry.setInterval(1000);
    connect(&m_retry, &QTimer::timeout, this, &SerialSource::tryOpen);
}

void SerialSource::start() { tryOpen(); }

void SerialSource::stop() {
    m_retry.stop();
    if (m_serial.isOpen()) m_serial.close();
}

QList<QSerialPortInfo> SerialSource::usablePorts() {
    QList<QSerialPortInfo> out;
    for (const QSerialPortInfo &p : QSerialPortInfo::availablePorts()) {
#ifdef Q_OS_MACOS
        if (p.portName().startsWith("tty.")) continue;
#endif
        out << p;
    }
    return out;
}

QString SerialSource::describePort(const QSerialPortInfo &info) {
    const QString ids = (info.hasVendorIdentifier() && info.hasProductIdentifier())
        ? QString("%1:%2").arg(info.vendorIdentifier(), 4, 16, QChar('0'))
                          .arg(info.productIdentifier(), 4, 16, QChar('0'))
        : QString("----:----");
    const char *chip = vidName(info);
    return QString("%1  %2  %3").arg(info.systemLocation(), -34).arg(ids)
        .arg(chip ? QString(chip) : info.description());
}

QString SerialSource::resolvePort(const QString &wanted) {
    if (wanted != "auto") return wanted;
    for (const QSerialPortInfo &p : usablePorts())
        if (vidName(p)) return p.systemLocation();
    return {};
}

void SerialSource::tryOpen() {
    if (m_serial.isOpen()) { m_retry.stop(); return; }
    const QString name = resolvePort(m_wanted);
    if (name.isEmpty()) {
        emit statusChanged("waiting for board: no ESP32 serial port found");
        m_retry.start();
        return;
    }
    m_serial.setPortName(name);
    m_serial.setBaudRate(m_baud);
    if (m_serial.open(QIODevice::ReadWrite)) {
        // Same as idf.py monitor: release DTR/RTS so the board's auto-reset
        // circuit doesn't hold it in reset or bootloader mode.
        m_serial.setDataTerminalReady(false);
        m_serial.setRequestToSend(false);
        m_buf.clear();
        m_retry.stop();
        m_description = QString("serial %1 @ %2").arg(name).arg(m_baud);
        emit statusChanged(QString("connected: %1 @ %2 baud").arg(name).arg(m_baud));
    } else {
        emit statusChanged(QString("cannot open %1: %2 (retrying)").arg(name, m_serial.errorString()));
        m_retry.start();
    }
}

bool SerialSource::sendLine(const QString &line) {
    if (!m_serial.isOpen()) return false;
    const QByteArray bytes = line.toUtf8() + '\n';
    return m_serial.write(bytes) == bytes.size();
}

void SerialSource::onReadyRead() {
    m_buf += m_serial.readAll();
    qsizetype nl;
    while ((nl = m_buf.indexOf('\n')) >= 0) {
        emit lineReceived(QString::fromUtf8(m_buf.constData(), nl));
        m_buf.remove(0, nl + 1);
    }
    if (m_buf.size() > kMaxLineBytes) m_buf.clear();   // no newline in 64 KB: garbage
}

void SerialSource::onError(QSerialPort::SerialPortError error) {
    switch (error) {
    case QSerialPort::ResourceError:          // unplugged while open
    case QSerialPort::DeviceNotFoundError:
    case QSerialPort::PermissionError: {
        const QString msg = m_serial.errorString();
        if (m_serial.isOpen()) m_serial.close();
        emit statusChanged(QString("disconnected (%1); retrying").arg(msg));
        m_retry.start();
        break;
    }
    default:
        break;
    }
}

// ===========================================================================
// ReplaySource
// ===========================================================================

namespace {
constexpr qint64 kGapSkipMs = 5000;      // skip idle gaps longer than this
constexpr qint64 kRebootJumpMs = 1000;
}  // namespace

ReplaySource::ReplaySource(const QString &path, double speed, QObject *parent)
    : LineSource(parent), m_path(path), m_speed(std::max(speed, 0.01)) {
    m_description = QString("replay %1").arg(QFileInfo(path).fileName());
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        m_error = f.errorString();
        return;
    }
    QTextStream in(&f);
    while (!in.atEnd()) {
        const QString line = in.readLine();
        m_lines << line;
        const auto rec = parseLine(line);
        if (!rec) m_times.emplace_back(std::nullopt);
        else m_times.emplace_back(std::visit([](const auto &r) { return r.tMs; }, *rec));
    }
    m_loaded = true;
    m_timer.setInterval(20);
    connect(&m_timer, &QTimer::timeout, this, &ReplaySource::tick);
}

void ReplaySource::start() {
    m_wall.start();
    m_lastWallMs = 0;
    m_timer.start();
    emit statusChanged(QString("replaying %1 (%2 lines)").arg(QFileInfo(m_path).fileName())
                           .arg(m_lines.size()));
}

void ReplaySource::stop() { m_timer.stop(); }

void ReplaySource::setPaused(bool paused) { m_paused = paused; }

void ReplaySource::setSpeed(double speed) { m_speed = std::max(speed, 0.01); }

void ReplaySource::seek(double fraction) {
    m_idx = static_cast<qsizetype>(std::clamp(fraction, 0.0, 1.0) * m_lines.size());
    m_vt.reset();
    m_lastT.reset();
    emit resetRequested();
    emit progressChanged(m_lines.isEmpty() ? 1.0 : double(m_idx) / m_lines.size());
}

std::optional<qint64> ReplaySource::nextTime(qsizetype from) const {
    for (qsizetype i = from; i < m_lines.size(); ++i)
        if (m_times[i]) return m_times[i];
    return std::nullopt;
}

void ReplaySource::tick() {
    const qint64 nowMs = m_wall.elapsed();
    const double elapsed = double(nowMs - m_lastWallMs) * m_speed;
    m_lastWallMs = nowMs;
    if (m_paused || m_idx >= m_lines.size()) return;
    if (!m_vt) m_vt = double(nextTime(m_idx).value_or(0));
    *m_vt += elapsed;

    while (m_idx < m_lines.size()) {
        if (const auto t = m_times[m_idx]) {
            if (m_lastT && *t < *m_lastT - kRebootJumpMs) m_vt = double(*t);   // reboot in log
            if (*t > *m_vt + kGapSkipMs) m_vt = double(*t);                    // long idle gap
            if (*t > *m_vt) break;
            m_lastT = *t;
        }
        emit lineReceived(m_lines[m_idx]);
        ++m_idx;
    }
    emit progressChanged(m_lines.isEmpty() ? 1.0 : double(m_idx) / m_lines.size());
    if (m_idx >= m_lines.size())
        emit statusChanged(QString("replay finished (%1)").arg(QFileInfo(m_path).fileName()));
}

}  // namespace ips
