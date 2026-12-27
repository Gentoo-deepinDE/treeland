// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QVector>
#include <QtQmlIntegration/qqmlintegration.h>


namespace WobbleGrid {
inline constexpr int Columns = 20;
inline constexpr int Rows = 20;
inline constexpr int VertexCount = (Columns + 1) * (Rows + 1);

inline constexpr int index(int column, int row)
{
    return row * (Columns + 1) + column;
}
} // namespace WobbleGrid

// Renders the layer's offscreen window texture through a dynamic triangle mesh
// whose vertices are displaced by SurfaceWrapper's spring simulation.
class WobbleLayerEffect : public QQuickItem
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QObject *source READ source WRITE setSource NOTIFY sourceChanged FINAL)

public:
    explicit WobbleLayerEffect(QQuickItem *parent = nullptr);
    ~WobbleLayerEffect() override;

    QObject *source() const { return m_source; }
    void setSource(QObject *source);

    void setWobbleMesh(const QVector<QPointF> &offsets, qreal margin);

protected:
    void componentComplete() override;
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override;

Q_SIGNALS:
    void sourceChanged();

private:
    void connectSource();

    QPointer<QObject> m_source;
    QVector<QPointF> m_offsets;
    qreal m_margin = 0;
    bool m_complete = false;
};
