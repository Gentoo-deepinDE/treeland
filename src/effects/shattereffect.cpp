// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "effects/shattereffect.h"

#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGTexture>
#include <QSGTextureMaterial>
#include <QSGTextureProvider>

#include <cmath>

namespace {
// Large enough for the densest shard grid; actual counts are reduced per frame.
constexpr int kMaxColumns = 24;
constexpr int kMaxRows = 20;
constexpr int kMaxShards = kMaxColumns * kMaxRows;
constexpr int kMaxVertices = kMaxShards * 4;
constexpr int kMaxIndices = kMaxShards * 6;

class ShatterGeometryNode : public QSGGeometryNode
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

quint32 shardHash(quint32 x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

qreal hashUnit(quint32 &state)
{
    state = shardHash(state + 0x9e3779b9U);
    return qreal(state & 0xffffffU) / qreal(0x1000000U);
}
} // namespace

ShatterLayerEffect::ShatterLayerEffect(QQuickItem *parent)
    : QQuickItem(parent)
{
    setFlag(ItemHasContents, true);
    setFlag(ItemObservesViewport, false);
}

ShatterLayerEffect::~ShatterLayerEffect() = default;

void ShatterLayerEffect::setSource(QObject *source)
{
    if (m_source == source)
        return;
    m_source = source;
    update();
    Q_EMIT sourceChanged();
}

void ShatterLayerEffect::setProgress(qreal progress)
{
    progress = qBound(0.0, progress, 1.0);
    if (qFuzzyCompare(m_progress, progress))
        return;
    m_progress = progress;
    update();
    Q_EMIT progressChanged();
}

QSGNode *ShatterLayerEffect::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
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

    auto *node = static_cast<ShatterGeometryNode *>(oldNode);
    if (!node) {
        node = new ShatterGeometryNode;
        auto *geometry = new QSGGeometry(QSGGeometry::defaultAttributes_TexturedPoint2D(),
                                         kMaxVertices,
                                         kMaxIndices,
                                         QSGGeometry::UnsignedShortType);
        geometry->setDrawingMode(QSGGeometry::DrawTriangles);
        geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
        geometry->setIndexDataPattern(QSGGeometry::DynamicPattern);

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
    if (width < 2.0 || height < 2.0)
        return node;

    const int columns = qBound(4, int(std::ceil(width / 64.0)), kMaxColumns);
    const int rows = qBound(4, int(std::ceil(height / 64.0)), kMaxRows);
    const qreal cellWidth = width / columns;
    const qreal cellHeight = height / rows;
    const qreal t = m_progress;
    const qreal travel = t * t;
    const qreal fall = travel * t;

    auto *geometry = node->geometry();
    geometry->setVertexCount(columns * rows * 4);
    geometry->setIndexCount(columns * rows * 6);

    QSGGeometry::TexturedPoint2D *vertices = geometry->vertexDataAsTexturedPoint2D();
    quint16 *indices = geometry->indexDataAsUShort();
    int vertexCursor = 0;
    int indexCursor = 0;
    int shard = 0;

    for (int row = 0; row < rows; ++row) {
        for (int column = 0; column < columns; ++column) {
            const qreal left = column * cellWidth;
            const qreal top = row * cellHeight;
            const qreal centerX = left + cellWidth / 2;
            const qreal centerY = top + cellHeight / 2;

            quint32 state = shardHash(quint32(shard + 1));
            const qreal jitterX = hashUnit(state) * 2.0 - 1.0;
            const qreal jitterY = hashUnit(state) * 2.0 - 1.0;
            const qreal spin = (hashUnit(state) * 2.0 - 1.0) * 2.0 * M_PI;

            const qreal radialX = (centerX / width - 0.5) * 2.0;
            const qreal radialY = (centerY / height - 0.5) * 2.0;
            const qreal shiftX = (radialX * 0.55 + jitterX * 0.35) * travel * width * 0.55;
            const qreal shiftY = (radialY * 0.55 + jitterY * 0.35) * travel * height * 0.55
                + fall * height * 0.45;
            const qreal angle = spin * travel;
            const qreal cosA = std::cos(angle);
            const qreal sinA = std::sin(angle);

            const qreal corners[4][2] = {
                { left, top },
                { left + cellWidth, top },
                { left + cellWidth, top + cellHeight },
                { left, top + cellHeight },
            };
            const QPointF center(centerX + shiftX, centerY + shiftY);

            for (int corner = 0; corner < 4; ++corner) {
                const qreal dx = corners[corner][0] - centerX;
                const qreal dy = corners[corner][1] - centerY;
                const qreal rx = dx * cosA - dy * sinA;
                const qreal ry = dx * sinA + dy * cosA;
                const qreal u = corners[corner][0] / width;
                const qreal v = corners[corner][1] / height;
                vertices[vertexCursor++].set(float(center.x() + rx),
                                             float(center.y() + ry),
                                             float(u),
                                             float(v));
            }

            const quint16 base = quint16(shard * 4);
            indices[indexCursor++] = base;
            indices[indexCursor++] = quint16(base + 1);
            indices[indexCursor++] = quint16(base + 2);
            indices[indexCursor++] = base;
            indices[indexCursor++] = quint16(base + 2);
            indices[indexCursor++] = quint16(base + 3);
            ++shard;
        }
    }

    geometry->markVertexDataDirty();
    geometry->markIndexDataDirty();
    node->markDirty(QSGNode::DirtyGeometry);
    return node;
}
