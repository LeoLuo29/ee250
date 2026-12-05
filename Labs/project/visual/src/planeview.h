// To-scale drawing of the room on one plane: top view (x-y) or side view (x-z),
// with anchors, the fading trace of each method, the current position and its
// uncertainty ellipse.
#pragma once

#include "roomconfig.h"
#include "tracemodel.h"
#include "viewtransform.h"

#include <QSet>
#include <QWidget>

#include <optional>

namespace ips {

struct Truth { double x, y, z; };

class PlaneView : public QWidget {
    Q_OBJECT
public:
    enum class Plane { XY, XZ };

    PlaneView(Plane plane, const TraceModel *model, const RoomConfig *room,
              const QSet<QString> *enabled, std::optional<Truth> truth,
              QWidget *parent = nullptr);

    void setTruth(std::optional<Truth> truth) { m_truth = truth; update(); }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    std::optional<QPointF> uv(const PosRecord &r) const;      // plane coordinates (m)
    std::optional<QPointF> sigma(const PosRecord &r) const;   // 1-sigma per axis (m)
    void drawRoom(QPainter &p, const ViewTransform &tf) const;
    void drawAnchors(QPainter &p, const ViewTransform &tf) const;
    void drawMethod(QPainter &p, const ViewTransform &tf, const QString &method) const;
    void drawTruth(QPainter &p, const ViewTransform &tf) const;

    Plane m_plane;
    const TraceModel *m_model;
    const RoomConfig *m_room;
    const QSet<QString> *m_enabled;
    std::optional<Truth> m_truth;
    double m_vSize;
    QString m_title;
};

}  // namespace ips
