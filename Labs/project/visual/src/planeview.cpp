#include "planeview.h"

#include "style.h"

#include <QFontMetricsF>
#include <QPainter>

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
    // Keep traces and uncertainty ellipses inside the room (plus a small margin).
    p.save();
    p.setClipRect(QRectF(tf.toPx(0, m_vSize), tf.toPx(m_room->sizeX, 0)).adjusted(-8, -8, 8, 8));
    for (const QString &m : m_model->methods())
        if (m_enabled->contains(m)) drawMethod(p, tf, m);
    p.restore();
    drawTruth(p, tf);
    drawAnchors(p, tf);   // last, so traces and ellipses never hide them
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
    // Anchors can sit anywhere in the room (corners, walls, mid-room, close
    // together), so labels are placed by search, not by assuming corners.
    const double now = hostNowSeconds();
    const QFont base = font();
    QFont idFont = base;
    idFont.setBold(true);
    idFont.setPointSizeF(base.pointSizeF() * 0.85);
    QFont labelFont = base;
    labelFont.setPointSizeF(base.pointSizeF() * 0.85);
    const QFontMetricsF fm(labelFont);
    const QRectF bounds = QRectF(rect()).adjusted(2, 2, -2, -2);
    constexpr double kR = 11;     // marker radius (px)
    constexpr double kGap = 3;    // marker-to-label gap (px)

    struct Mark { const Anchor *a; QPointF c; QColor color; };
    QList<Mark> marks;
    for (const Anchor &a : m_room->anchors)
        marks << Mark{&a, tf.toPx(a.x, m_plane == Plane::XY ? a.y : a.z),
                      style::stationLinkColor(m_model->stationLink(a.id, now))};

    // 1) Markers, colored by link to the mobile (grey = unknown), id inside.
    for (const Mark &m : marks) {
        p.setPen(pen(Qt::white, 2));
        p.setBrush(m.color);
        p.drawEllipse(m.c, kR, kR);
        p.setFont(idFont);
        p.setPen(Qt::white);
        p.drawText(QRectF(m.c.x() - kR, m.c.y() - kR, 2 * kR, 2 * kR), Qt::AlignCenter,
                   QString::number(m.a->id));
    }

    // 2) Labels with the full 3D position. Every marker is an obstacle, and so
    //    is every label already placed; each label tries the spots around its
    //    own marker (room-interior side first) and takes the least-blocked one.
    QList<QRectF> obstacles;
    for (const Mark &m : marks) obstacles << QRectF(m.c - QPointF(kR, kR), QSizeF(2 * kR, 2 * kR));
    auto overlap = [](const QRectF &a, const QRectF &b) {
        const QRectF i = a.intersected(b);
        return i.isEmpty() ? 0.0 : i.width() * i.height();
    };

    for (const Mark &m : marks) {
        const Anchor &a = *m.a;
        const QString text = QString("A%1 (%2, %3, %4)")
                                 .arg(a.id)
                                 .arg(a.x, 0, 'f', 1)
                                 .arg(a.y, 0, 'f', 1)
                                 .arg(a.z, 0, 'f', 1);
        const QSizeF sz(fm.horizontalAdvance(text) + 8, fm.height() + 4);
        const double w = sz.width(), h = sz.height(), x = m.c.x(), y = m.c.y();
        const double rightX = x + kR + kGap, leftX = x - kR - kGap - w;
        const double upY = y - kR - h + 4, downY = y + kR - 4;   // diagonal, hugging the marker
        // Prefer the side facing the room's center, then the others.
        const QPointF center = tf.toPx(m_room->sizeX / 2, m_vSize / 2);
        const bool inRight = center.x() >= x, inUp = center.y() <= y;
        const double hx[2] = {inRight ? rightX : leftX, inRight ? leftX : rightX};
        const double vy[2] = {inUp ? upY : downY, inUp ? downY : upY};
        QList<QRectF> spots = {
            {QPointF(hx[0], vy[0]), sz}, {QPointF(hx[0], vy[1]), sz},
            {QPointF(hx[1], vy[0]), sz}, {QPointF(hx[1], vy[1]), sz},
            {QPointF(hx[0], y - h / 2), sz}, {QPointF(hx[1], y - h / 2), sz},
            {QPointF(x - w / 2, y - kR - kGap - h), sz}, {QPointF(x - w / 2, y + kR + kGap), sz},
        };
        QRectF best;
        double bestCost = -1;
        for (const QRectF &s : spots) {
            double cost = 0;
            if (!bounds.contains(s)) cost += 1e6 - overlap(s, bounds);   // off-screen is worst
            for (const QRectF &o : obstacles) cost += overlap(s, o);
            if (bestCost < 0 || cost < bestCost) { best = s; bestCost = cost; }
            if (cost == 0) break;
        }
        // If every spot was partly off-screen, pull the best one back inside.
        best.moveLeft(qBound(bounds.left(), best.left(), bounds.right() - w));
        best.moveTop(qBound(bounds.top(), best.top(), bounds.bottom() - h));
        obstacles << best;

        p.setPen(pen(style::withAlpha(m.color, 200)));
        p.setBrush(style::withAlpha(Qt::white, 225));
        p.drawRoundedRect(best, 4, 4);
        p.setFont(labelFont);
        p.setPen(m.color.darker(130));
        p.drawText(best, Qt::AlignCenter, text);
    }
    p.setFont(base);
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
