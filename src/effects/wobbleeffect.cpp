// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "effects/wobbleeffect.h"
#include "surface/surfacewrapper.h"

#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGTexture>
#include <QSGTextureMaterial>
#include <QSGTextureProvider>

namespace {
constexpr int kTriangleIndexCount = WobbleGrid::Columns * WobbleGrid::Rows * 6;

class WobbleGeometryNode : public QSGGeometryNode
{
public:
    void setLayerTexture(QSGTexture *texture)
    {
        m_dynamicTexture = qobject_cast<QSGDynamicTexture *>(texture);
        setFlag(QSGNode::UsePreprocess, m_dynamicTexture != nullptr);
    }

    void preprocess() override
    {
        if (m_dynamicTexture)
            m_dynamicTexture->updateTexture();
    }

private:
    QSGDynamicTexture *m_dynamicTexture = nullptr;
};
} // namespace

WobbleLayerEffect::WobbleLayerEffect(QQuickItem *parent)
    : QQuickItem(parent)
{
    setFlag(ItemHasContents, true);
    setFlag(ItemObservesViewport, false);
}

WobbleLayerEffect::~WobbleLayerEffect() = default;

void WobbleLayerEffect::setSource(QObject *source)
{
    if (m_source == source)
        return;
    m_source = source;
    if (m_complete)
        connectSource();
    Q_EMIT sourceChanged();
}

void WobbleLayerEffect::setWobbleMesh(const QVector<QPointF> &offsets, qreal margin)
{
    m_offsets = offsets;
    m_margin = margin;
    update();
}

void WobbleLayerEffect::componentComplete()
{
    QQuickItem::componentComplete();
    m_complete = true;
    connectSource();
}

void WobbleLayerEffect::connectSource()
{
    auto *sourceItem = qobject_cast<QQuickItem *>(m_source.data());
    if (!sourceItem)
        return;

    if (QQuickItem *sourceTarget = sourceItem->property("sourceItem").value<QQuickItem *>()) {
        if (auto *wrapper = qobject_cast<SurfaceWrapper *>(sourceTarget))
            wrapper->attachWobbleEffect(this);
    }

    update();
}

QSGNode *WobbleLayerEffect::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    auto *sourceItem = qobject_cast<QQuickItem *>(m_source.data());
    if (!sourceItem)
        return oldNode;

    QSGTextureProvider *provider = sourceItem->textureProvider();
    if (!provider)
        return oldNode;

    QSGTexture *texture = provider->texture();
    if (!texture)
        return oldNode;

    auto *node = static_cast<WobbleGeometryNode *>(oldNode);
    if (!node) {
        node = new WobbleGeometryNode;
        auto *geometry = new QSGGeometry(QSGGeometry::defaultAttributes_TexturedPoint2D(),
                                         WobbleGrid::VertexCount,
                                         kTriangleIndexCount,
                                         QSGGeometry::UnsignedShortType);
        geometry->setDrawingMode(QSGGeometry::DrawTriangles);
        geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
        geometry->setIndexDataPattern(QSGGeometry::StaticPattern);

        quint16 *indices = geometry->indexDataAsUShort();
        int cursor = 0;
        for (int row = 0; row < WobbleGrid::Rows; ++row) {
            for (int column = 0; column < WobbleGrid::Columns; ++column) {
                const int topLeft = WobbleGrid::index(column, row);
                const int topRight = WobbleGrid::index(column + 1, row);
                const int bottomLeft = WobbleGrid::index(column, row + 1);
                const int bottomRight = WobbleGrid::index(column + 1, row + 1);
                indices[cursor++] = quint16(topLeft);
                indices[cursor++] = quint16(topRight);
                indices[cursor++] = quint16(bottomRight);
                indices[cursor++] = quint16(topLeft);
                indices[cursor++] = quint16(bottomRight);
                indices[cursor++] = quint16(bottomLeft);
            }
        }

        auto *material = new QSGTextureMaterial;
        material->setFiltering(QSGTexture::Linear);
        material->setMipmapFiltering(QSGTexture::None);
        material->setHorizontalWrapMode(QSGTexture::ClampToEdge);
        material->setVerticalWrapMode(QSGTexture::ClampToEdge);

        node->setGeometry(geometry);
        node->setFlag(QSGNode::OwnsGeometry, true);
        node->setMaterial(material);
        node->setFlag(QSGNode::OwnsMaterial, true);
    }

    auto *material = static_cast<QSGTextureMaterial *>(node->material());
    if (material->texture() != texture) {
        material->setTexture(texture);
        node->setLayerTexture(texture);
        node->markDirty(QSGNode::DirtyMaterial);
    }

    const qreal width = this->width();
    const qreal height = this->height();
    const qreal margin = m_margin;
    const qreal totalWidth = width + 2 * margin;
    const qreal totalHeight = height + 2 * margin;

    QSGGeometry::TexturedPoint2D *vertices =
        node->geometry()->vertexDataAsTexturedPoint2D();
    int vertexIndex = 0;
    for (int row = 0; row <= WobbleGrid::Rows; ++row) {
        const qreal v = qreal(row) / WobbleGrid::Rows;
        for (int column = 0; column <= WobbleGrid::Columns; ++column) {
            const qreal u = qreal(column) / WobbleGrid::Columns;
            const QPointF offset = vertexIndex < m_offsets.size()
                ? m_offsets.at(vertexIndex)
                : QPointF();
            const qreal x = -margin + u * totalWidth + offset.x();
            const qreal y = -margin + v * totalHeight + offset.y();
            vertices[vertexIndex].set(float(x), float(y), float(u), float(v));
            ++vertexIndex;
        }
    }

    node->geometry()->markVertexDataDirty();
    node->markDirty(QSGNode::DirtyGeometry);
    return node;
}
