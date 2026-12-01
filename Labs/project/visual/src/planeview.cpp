#include "planeview.h"

#include "style.h"

#include <QPainter>
#include <QPolygonF>

#include <cmath>

namespace ips {

namespace {

QPen pen(const QColor &c, double width = 1.0, Qt::PenStyle st = Qt::SolidLine) {
    QPen p(c, width);
    p.setStyle(st);
    return p;
}

}  // namespace

PlaneView::PlaneView(Plane plane, const TraceModel *model, const RoomConfig *room,
                     const QSet<QString> *enabled, std::optional<Truth> truth, QWidget *parent)
    : QWidget(parent), m_plane(plane), m_model(model), m_room(room), m_enabled(enabled),
      m_truth(truth) {
    m_vSize = (plane == Plane::XY) ? room->sizeY : room->sizeZ;
    m_title = (plane == Plane::XY) ? "Top view (x-y)" : "Side view (x-z)";
    setMinimumSize(260, 200);
}

std::optional<QPointF> PlaneView::uv(const PosRecord &r) const {
    const auto &v = (m_plane == Plane::XY) ? r.y : r.z;
    if (!r.x || !v) return std::nullopt;
    return QPointF(*r.x, *v);
}

std::optional<QPointF> PlaneView::sigma(const PosRecord &r) const {
    const auto &sv = (m_plane == Plane::XY) ? r.sy : r.sz;
    if (!r.sx || !sv) return std::nullopt;
    return QPointF(*r.sx, *sv);
}

void PlaneView::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), Qt::white);
    const ViewTransform tf = ViewTransform::fit(m_room->sizeX, m_vSize, width(), height(), 40);
    drawRoom(p, tf);
    drawAnchors(p, tf);
    // Keep traces and uncertainty ellipses inside the room (plus a small margin).
    p.save();
    p.setClipRect(QRectF(tf.toPx(0, m_vSize), tf.toPx(m_room->sizeX, 0)).adjusted(-8, -8, 8, 8));
    for (const QString &m : m_model->methods())
        if (m_enabled->contains(m)) drawMethod(p, tf, m);
    p.restore();
    drawTruth(p, tf);
    p.setPen(style::kText);
    p.setFont(font());
    p.drawText(QPointF(10, 18), m_title);
}

void PlaneView::drawRoom(QPainter &p, const ViewTransform &tf) const {
    const QRectF room(tf.toPx(0, m_vSize), tf.toPx(m_room->sizeX, 0));
    p.fillRect(room, style::kRoomFill);
    QFont small = font();
    small.setPointSizeF(font().pointSizeF() * 0.8);
    p.setFont(small);
    const QColor label = style::withAlpha(style::kText, 160);
    for (int i = 0; i <= int(m_room->sizeX); ++i) {       // 1 m grid
        const QPointF a = tf.toPx(i, 0), b = tf.toPx(i, m_vSize);
        p.setPen(style::kGrid);
        p.drawLine(a, b);
        p.setPen(label);
        p.drawText(a + QPointF(-3, 14), QString::number(i));
    }
    for (int j = 0; j <= int(m_vSize); ++j) {
        const QPointF a = tf.toPx(0, j), b = tf.toPx(m_room->sizeX, j);
        p.setPen(style::kGrid);
        p.drawLine(a, b);
        p.setPen(label);
        p.drawText(a + QPointF(-16, 4), QString::number(j));
    }
    p.setPen(pen(style::kRoomEdge, 2));
    p.setBrush(Qt::NoBrush);
    p.drawRect(room);
    p.setPen(label);
    p.drawText(room.bottomRight() + QPointF(-30, 28), "x (m)");
    p.drawText(room.topLeft() + QPointF(-34, -6), m_plane == Plane::XY ? "y (m)" : "z (m)");
}

void PlaneView::drawAnchors(QPainter &p, const ViewTransform &tf) const {
    const double now = hostNowSeconds();
    for (const Anchor &a : m_room->anchors) {
        const QPointF c = tf.toPx(a.x, m_plane == Plane::XY ? a.y : a.z);
        // Anchor marker colored by its link to the mobile (grey = unknown).
        const QColor color = style::stationLinkColor(m_model->stationLink(a.id, now));
        const QPolygonF tri({c + QPointF(0, -8), c + QPointF(-7, 5), c + QPointF(7, 5)});
        p.setPen(pen(Qt::white));
        p.setBrush(color);
        p.drawPolygon(tri);
        const QString text = (m_plane == Plane::XY)
            ? QString("A%1 z=%2").arg(a.id).arg(a.z, 0, 'f', 1)
            : QString("A%1 y=%2").arg(a.id).arg(a.y, 0, 'f', 1);
        p.setPen(color);
        const double lx = c.x() < width() - 70 ? c.x() + 9 : c.x() - 70;   // stay inside
        const double ly = c.y() > 24 ? c.y() - 6 : c.y() + 18;
        p.drawText(QPointF(lx, ly), text);
    }
    p.setBrush(Qt::NoBrush);
}

void PlaneView::drawMethod(QPainter &p, const ViewTransform &tf, const QString &method) const {
    const QColor color = style::methodColor(method);
    std::vector<QPointF> pts;
    for (const PosRecord &r : m_model->trail(method))
        if (auto w = uv(r)) pts.push_back(tf.toPx(w->x(), w->y()));
    const size_t n = pts.size();

    // Fading trace: older segments are more transparent.
    for (size_t i = 1; i < n; ++i) {
        p.setPen(pen(style::withAlpha(color, int(25 + 205.0 * i / n)), 2.0));
        p.drawLine(pts[i - 1], pts[i]);
    }
    p.setPen(Qt::NoPen);
    for (size_t i = 0; i < n; ++i) {
        p.setBrush(style::withAlpha(color, int(20 + 120.0 * (i + 1) / n)));
        p.drawEllipse(pts[i], 2.2, 2.2);
    }

    const auto latest = m_model->latest(method);
    if (!latest) return;
    // fixed-z method: show the assumed height as a dashed line
    if (m_plane == Plane::XZ && method == "fixedz" && latest->z) {
        p.setPen(pen(style::withAlpha(color, 140), 1, Qt::DashLine));
        p.drawLine(tf.toPx(0, *latest->z), tf.toPx(m_room->sizeX, *latest->z));
    }
    const auto w = uv(*latest);
    if (!w) return;
    const QPointF c = tf.toPx(w->x(), w->y());
    if (const auto s = sigma(*latest)) {
        p.setPen(pen(style::withAlpha(color, 150)));
        p.setBrush(style::withAlpha(color, 40));
        p.drawEllipse(c, tf.lengthPx(s->x()), tf.lengthPx(s->y()));
    }
    p.setPen(pen(Qt::white, 2));
    p.setBrush(color);
    p.drawEllipse(c, 6.5, 6.5);
    p.setBrush(Qt::NoBrush);
}

void PlaneView::drawTruth(QPainter &p, const ViewTransform &tf) const {
    if (!m_truth) return;
    const QPointF c = tf.toPx(m_truth->x, m_plane == Plane::XY ? m_truth->y : m_truth->z);
    p.setPen(pen(style::kTruth, 2));
    p.drawLine(c + QPointF(-7, -7), c + QPointF(7, 7));
    p.drawLine(c + QPointF(-7, 7), c + QPointF(7, -7));
}

}  // namespace ips
