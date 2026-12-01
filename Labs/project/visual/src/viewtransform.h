// World (meters, v pointing UP) <-> widget pixels (py pointing DOWN).
#pragma once

#include <QPointF>

#include <algorithm>
#include <stdexcept>

namespace ips {

struct ViewTransform {
    double scale = 1;      // pixels per meter
    double originPx = 0;   // pixel x of u = 0
    double originPy = 0;   // pixel y of v = 0 (bottom edge of the room)

    QPointF toPx(double u, double v) const { return {originPx + u * scale, originPy - v * scale}; }
    QPointF toWorld(double px, double py) const {
        return {(px - originPx) / scale, (originPy - py) / scale};
    }
    double lengthPx(double meters) const { return meters * scale; }

    // Largest uniform scale that fits a worldW x worldH room into the widget
    // with `margin` pixels on every side, centered.
    static ViewTransform fit(double worldW, double worldH, double pxW, double pxH,
                             double margin = 40) {
        if (worldW <= 0 || worldH <= 0) throw std::invalid_argument("world size must be positive");
        const double availW = std::max(pxW - 2 * margin, 1.0);
        const double availH = std::max(pxH - 2 * margin, 1.0);
        const double s = std::min(availW / worldW, availH / worldH);
        return {s, (pxW - worldW * s) / 2, (pxH + worldH * s) / 2};
    }
};

}  // namespace ips
