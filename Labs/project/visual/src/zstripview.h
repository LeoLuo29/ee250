// z of each method over the last trail-length seconds (z is the noisiest axis).
#pragma once

#include "planeview.h"

namespace ips {

class ZStripView : public QWidget {
    Q_OBJECT
public:
    ZStripView(const TraceModel *model, const RoomConfig *room, const QSet<QString> *enabled,
               std::optional<Truth> truth, QWidget *parent = nullptr);

    void setTruth(std::optional<Truth> truth) { m_truth = truth; update(); }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    const TraceModel *m_model;
    const RoomConfig *m_room;
    const QSet<QString> *m_enabled;
    std::optional<Truth> m_truth;
};

}  // namespace ips
