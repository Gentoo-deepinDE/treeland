// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <QAbstractListModel>
#include <QDBusArgument>
#include <QDBusContext>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QRectF>

#include <wglobal.h>
#include <wseat.h>
#include <wsurface.h>

QT_BEGIN_NAMESPACE
class QInputEvent;
class QQuickItem;
QT_END_NAMESPACE

WAYLIB_SERVER_BEGIN_NAMESPACE
class WSeat;
class WSurface;
WAYLIB_SERVER_END_NAMESPACE

WAYLIB_SERVER_USE_NAMESPACE

struct wlr_drag;

class SurfaceWrapper;
class WaylandServer;

struct PortalWindowInfo
{
    QString uuid;
    QString title;
    QString appId;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};
Q_DECLARE_METATYPE(PortalWindowInfo)
Q_DECLARE_METATYPE(QList<PortalWindowInfo>)

QDBusArgument &operator<<(QDBusArgument &argument, const PortalWindowInfo &info);
const QDBusArgument &operator>>(const QDBusArgument &argument, PortalWindowInfo &info);

class PortalWindowModel : public QAbstractListModel
{
    Q_OBJECT
public:
    enum Roles {
        WrapperRole = Qt::UserRole + 1,
        OriginalGeometryRole,
        TileGeometryRole,
        TitleRole,
        AppIdRole,
        UuidRole,
    };

    struct Entry
    {
        QPointer<SurfaceWrapper> wrapper;
        QRectF originalGeometry; // output-local coordinates
        QRectF tileGeometry;     // output-local coordinates
        QString uuid;
        QString title;
        QString appId;
    };

    explicit PortalWindowModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void resetEntries(QList<Entry> entries);
    const QList<Entry> &entries() const { return m_entries; }

private:
    QList<Entry> m_entries;
};

class PortalManager : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.gxde.Portal")
    Q_PROPERTY(PortalWindowModel *windowModel READ windowModel CONSTANT FINAL)
    Q_PROPERTY(int hoveredIndex READ hoveredIndex NOTIFY hoveredIndexChanged FINAL)

public:
    explicit PortalManager(WaylandServer *server, QObject *parent = nullptr);
    ~PortalManager() override;

    bool isActive() const { return m_active; }
    PortalWindowModel *windowModel() const { return m_model; }
    int hoveredIndex() const { return m_hoveredIndex; }

    void setDragSeat(WSeat *seat);
    bool handleInputEvent(WSeat *seat, QInputEvent *event);
    void onDragStarted(WSeat *seat);
    void onDragEnded(WSeat *seat);

public Q_SLOTS:
    bool BeginPortal(int x, int y, int width, int height);
    void CancelPortal();
    QList<PortalWindowInfo> ListWindows();
    QList<PortalWindowInfo> GetLayout();

Q_SIGNALS:
    void activeChanged();
    void hoveredIndexChanged();

private:
    struct DragState
    {
        QPointer<WSeat> seat;
    };

    QList<PortalWindowModel::Entry> buildEntries(const QRectF &outputRect) const;
    QRectF layoutArea(const QRectF &outputRect, const QRectF &panelRect) const;
    void updateHover(WSeat *seat, const QPointF &globalPos, uint32_t timestamp);
    void clearDragFocus();
    void releaseDrop(WSeat *seat, uint32_t timestamp);
    void closePortal(bool emitClosed, bool emitDropped, const QString &dropUuid, bool accepted,
                     bool clearFocus);
    void emitDbusSignal(const QString &name, const QVariantList &arguments = {});
    void updateFullscreen();
    QString uuidFor(SurfaceWrapper *wrapper) const;
    static QString mimeTypesFor(wlr_drag *drag);

    WaylandServer *m_server = nullptr;
    PortalWindowModel *m_model = nullptr;
    QPointer<QQuickItem> m_overlay;
    QPointer<WSeat> m_dragSeat;
    QPointer<WSeat> m_activeSeat;
    QPointer<WSurface> m_focusSurface;
    QPointer<SurfaceWrapper> m_focusWrapper;
    QPointer<SurfaceWrapper> m_fullscreenSurface;
    QMetaObject::Connection m_fullscreenConnection;
    QRectF m_outputRect;
    QRectF m_panelRect;
    QString m_pendingDropUuid;
    QString m_hoveredUuid;
    bool m_pendingDropAccepted = false;
    bool m_active = false;
    bool m_registered = false;
    bool m_lastFullscreen = false;
    int m_hoveredIndex = -1;
    int m_closeGeneration = 0;
};
