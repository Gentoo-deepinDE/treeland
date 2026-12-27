// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <QObject>
#include <QPointer>
#include <QQuickItem>
#include <QtQmlIntegration/qqmlintegration.h>

// Renders a captured window texture as a grid of shards that fly apart,
// rotate and fall as the close animation progresses.
class ShatterLayerEffect : public QQuickItem
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QObject *source READ source WRITE setSource NOTIFY sourceChanged FINAL)
    Q_PROPERTY(qreal progress READ progress WRITE setProgress NOTIFY progressChanged FINAL)

public:
    explicit ShatterLayerEffect(QQuickItem *parent = nullptr);
    ~ShatterLayerEffect() override;

    QObject *source() const { return m_source; }
    void setSource(QObject *source);

    qreal progress() const { return m_progress; }
    void setProgress(qreal progress);

protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override;

Q_SIGNALS:
    void sourceChanged();
    void progressChanged();

private:
    QPointer<QObject> m_source;
    qreal m_progress = 0;
};
