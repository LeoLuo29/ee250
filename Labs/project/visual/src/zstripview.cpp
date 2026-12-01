#include "zstripview.h"

#include "style.h"

#include <QPainter>
#include <QPolygonF>

#include <algorithm>

namespace ips {

namespace {
constexpr double kMarginL = 44, kMarginR = 12, kMarginT = 22, kMarginB = 20;
}

ZStripView::ZStripView(const TraceModel *model, const RoomConfig *room,
                       const QSet<QString> *enabled, std::optional<Truth> truth, QWidget *parent)
    : QWidget(parent), m_model(model), m_room(room), m_enabled(enabled), m_truth(truth) {
    setMinimumHeight(130);
}

void ZStripView::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), Qt::white);

    const double left = kMarginL, top = kMarginT;
    const double w = std::max(width() - kMarginL - kMarginR, 10.0);
    const double h = std::max(height() - kMarginT - kMarginB, 10.0);
    const double bottom = top + h;
    const double H = m_room->sizeZ;
    const double windowMs = m_model->trailSeconds() * 1000.0;
    auto yOf = [&](double z) { return bottom - std::clamp(z, 0.0, H) / H * h; };

    QFont small = font();
    small.setPointSizeF(font().pointSizeF() * 0.8);
    p.setFont(small);
    p.fillRect(QRectF(left, top, w, h), style::kRoomFill);
    const QColor label = style::withAlpha(style::kText, 160);
    for (int k = 0; k * 0.5 <= H + 1e-9; ++k) {          // grid every 0.5 m
        const double y = yOf(k * 0.5);
        p.setPen(style::kGrid);
        p.drawLine(QPointF(left, y), QPointF(left + w, y));
        if (k % 2 == 0) {
            p.setPen(label);
            p.drawText(QPointF(left - 30, y + 4), QString("%1 m").arg(k / 2));
        }
    }
    p.setPen(QPen(style::kRoomEdge, 1.5));
    p.setBrush(Qt::NoBrush);
    p.drawRect(QRectF(left, top, w, h));
    p.setPen(label);
    p.drawText(QPointF(left + w - 30, bottom + 14), "now");
    p.setFont(font());
    p.setPen(style::kText);
    p.drawText(QPointF(10, 15),
               QString("z over time (last %1 s)").arg(m_model->trailSeconds(), 0, 'f', 0));

    if (m_truth) {
        QPen dashed(style::kTruth, 1.5);
        dashed.setStyle(Qt::DashLine);
        p.setPen(dashed);
        p.drawLine(QPointF(left, yOf(m_truth->z)), QPointF(left + w, yOf(m_truth->z)));
    }

    const auto tEnd = m_model->latestTMs();
    if (!tEnd) return;
    const double tStart = double(*tEnd) - windowMs;
    for (const QString &m : m_model->methods()) {
        if (!m_enabled->contains(m)) continue;
        QPolygonF line;
        for (const PosRecord &r : m_model->trail(m))
            if (r.z) line << QPointF(left + (double(r.tMs) - tStart) / windowMs * w, yOf(*r.z));
        if (line.size() >= 2) {
            p.setPen(QPen(style::methodColor(m), 1.6));
            p.drawPolyline(line);
        }
    }
}

}  // namespace ips
