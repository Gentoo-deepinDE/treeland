// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "portalmanager.h"

#include "common/treelandlogging.h"
#include "core/qmlengine.h"
#include "core/rootsurfacecontainer.h"
#include "core/waylandserver.h"
#include "desktop/desktopenvironment.h"
#include "output/output.h"
#include "seat/seatmanager.h"
#include "surface/surfacewrapper.h"
#include "workspace/workspace.h"

#include <wcursor.h>
#include <woutputitem.h>
#include <wseat.h>
#include <wsurface.h>
#include <wtoplevelsurface.h>
#include <wlr_all.h>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QInputEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QQuickItem>
#include <QSinglePointEvent>
#include <QTimer>

#include <cmath>

QDBusArgument &operator<<(QDBusArgument &argument, const PortalWindowInfo &info)
{
    argument.beginStructure();
    argument << info.uuid << info.title << info.appId << info.x << info.y << info.width
             << info.height;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument, PortalWindowInfo &info)
{
    argument.beginStructure();
    argument >> info.uuid >> info.title >> info.appId >> info.x >> info.y >> info.width
        >> info.height;
    argument.endStructure();
    return argument;
}

PortalWindowModel::PortalWindowModel(QObject *parent)
    : QAbstractListModel(parent)
{
}

int PortalWindowModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_entries.size());
}

QVariant PortalWindowModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};

    const auto &entry = m_entries.at(index.row());
    switch (role) {
    case WrapperRole:
        return QVariant::fromValue(entry.wrapper.data());
    case OriginalGeometryRole:
        return entry.originalGeometry;
    case TileGeometryRole:
        return entry.tileGeometry;
    case TitleRole:
        return entry.title;
    case AppIdRole:
        return entry.appId;
    case UuidRole:
        return entry.uuid;
    default:
        return {};
    }
}

QHash<int, QByteArray> PortalWindowModel::roleNames() const
{
    return {
        { WrapperRole, "wrapper" },
        { OriginalGeometryRole, "originalGeometry" },
        { TileGeometryRole, "tileGeometry" },
        { TitleRole, "title" },
        { AppIdRole, "appId" },
        { UuidRole, "uuid" },
    };
}

void PortalWindowModel::resetEntries(QList<Entry> entries)
{
    beginResetModel();
    m_entries = std::move(entries);
    endResetModel();
}

PortalManager::PortalManager(WaylandServer *server, QObject *parent)
    : QObject(parent)
    , m_server(server)
    , m_model(new PortalWindowModel(this))
{
    qDBusRegisterMetaType<PortalWindowInfo>();
    qDBusRegisterMetaType<QList<PortalWindowInfo>>();

    if (!qEnvironmentVariableIsSet("DDM_DISPLAY_MANAGER")) {
        auto bus = QDBusConnection::sessionBus();
        if (bus.isConnected() && bus.registerService(QStringLiteral("org.gxde.Portal"))) {
            m_registered = bus.registerObject(QStringLiteral("/org/gxde/Portal"), this,
                                              QDBusConnection::ExportAllSlots);
            if (!m_registered) {
                qCWarning(lcTlCore) << "Failed to export org.gxde.Portal object";
                bus.unregisterService(QStringLiteral("org.gxde.Portal"));
            }
        } else {
            qCWarning(lcTlCore) << "Failed to register org.gxde.Portal service";
        }
    }

    if (m_server) {
        connect(m_server, &WaylandServer::activatedSurfaceChanged,
                this, &PortalManager::updateFullscreen);
    }
    updateFullscreen();
}

PortalManager::~PortalManager()
{
    if (m_registered) {
        auto bus = QDBusConnection::sessionBus();
        bus.unregisterObject(QStringLiteral("/org/gxde/Portal"));
        bus.unregisterService(QStringLiteral("org.gxde.Portal"));
    }
}

void PortalManager::emitDbusSignal(const QString &name, const QVariantList &arguments)
{
    if (m_registered) {
        QDBusMessage message = QDBusMessage::createSignal(QStringLiteral("/org/gxde/Portal"),
                                                          QStringLiteral("org.gxde.Portal"),
                                                          name);
        message.setArguments(arguments);
        QDBusConnection::sessionBus().send(message);
        return;
    }

    // Under DDM the compositor runs as the greeter user and cannot own a
    // service on the desktop user's session bus.  Forward the portal signals
    // through org.deepin.Compositor1 on the system bus; treeland-sd, which
    // runs inside the user session, re-emits them as org.gxde.Portal.
    QString internalName;
    if (name == QLatin1String("DragStarted"))
        internalName = QStringLiteral("PortalDragStarted");
    else if (name == QLatin1String("DragEnded"))
        internalName = QStringLiteral("PortalDragEnded");
    else if (name == QLatin1String("PortalDropped"))
        internalName = QStringLiteral("PortalDropped");
    else if (name == QLatin1String("PortalClosed"))
        internalName = QStringLiteral("PortalClosed");
    else if (name == QLatin1String("FullscreenChanged"))
        internalName = QStringLiteral("PortalFullscreenChanged");
    else
        return;

    QDBusMessage message = QDBusMessage::createSignal(QStringLiteral("/org/deepin/Compositor1"),
                                                      QStringLiteral("org.deepin.Compositor1"),
                                                      internalName);
    message.setArguments(arguments);
    QDBusConnection::systemBus().send(message);
}

QString PortalManager::uuidFor(SurfaceWrapper *wrapper) const
{
    return QString::number(reinterpret_cast<quintptr>(wrapper), 16);
}

QString PortalManager::mimeTypesFor(wlr_drag *drag)
{
    QStringList mimes;
    if (drag && drag->source) {
        const auto &array = drag->source->mime_types;
        const auto *types = static_cast<const char *const *>(array.data);
        const int count = int(array.size / sizeof(char *));
        for (int i = 0; i < count; ++i) {
            if (types && types[i])
                mimes.append(QString::fromLatin1(types[i]));
        }
    }
    return mimes.join(QLatin1Char(';'));
}

void PortalManager::setDragSeat(WSeat *seat)
{
    m_dragSeat = seat;
}

void PortalManager::onDragStarted(WSeat *seat)
{
    if (!seat || !seat->handle() || !seat->handle()->drag)
        return;
    m_dragSeat = seat;
    emitDbusSignal(QStringLiteral("DragStarted"),
                   { QVariant::fromValue(mimeTypesFor(seat->handle()->drag)) });
}

void PortalManager::onDragEnded(WSeat *seat)
{
    if (!m_active || (m_activeSeat && seat && m_activeSeat != seat)) {
        if (m_dragSeat == seat)
            m_dragSeat.clear();
        emitDbusSignal(QStringLiteral("DragEnded"));
        return;
    }

    QString uuid = m_pendingDropUuid;
    if (uuid.isEmpty())
        uuid = m_hoveredUuid;
    const bool accepted = m_pendingDropAccepted;
    QPointer<SurfaceWrapper> target;
    for (const auto &entry : m_model->entries()) {
        if (entry.uuid == uuid) {
            target = entry.wrapper;
            break;
        }
    }
    m_pendingDropUuid.clear();
    m_pendingDropAccepted = false;
    m_hoveredUuid.clear();
    m_dragSeat.clear();

    // Closing the overview and emitting D-Bus signals from inside the wlroots
    // drag destroy signal re-enters wlroots while it is tearing the drag down.
    // Defer the finish to the next event-loop iteration.
    QTimer::singleShot(0, this, [this, uuid, accepted, target]() {
        if (m_active) {
            closePortal(true, true, uuid, accepted, false);
            if (accepted && target && m_server)
                m_server->forceActivateSurface(target.data(), Qt::OtherFocusReason);
        }
        emitDbusSignal(QStringLiteral("DragEnded"));
    });
}

void PortalManager::updateFullscreen()
{
    SurfaceWrapper *window = nullptr;
    if (m_server && m_server->desktop())
        window = m_server->desktop()->activatedWindow();
    const bool fullscreen = window && window->surfaceState() == SurfaceWrapper::State::Fullscreen;
    if (window != m_fullscreenSurface) {
        if (m_fullscreenConnection)
            disconnect(m_fullscreenConnection);
        m_fullscreenSurface = window;
        if (window) {
            m_fullscreenConnection = connect(window, &SurfaceWrapper::surfaceStateChanged,
                                             this, &PortalManager::updateFullscreen);
        }
    }
    if (m_lastFullscreen == fullscreen)
        return;
    m_lastFullscreen = fullscreen;
    emitDbusSignal(QStringLiteral("FullscreenChanged"), { fullscreen });
}

QRectF PortalManager::layoutArea(const QRectF &outputRect, const QRectF &panelRect) const
{
    QRectF area = outputRect.adjusted(28, 28, -28, -28);
    if (panelRect.isValid() && panelRect.width() > 0 && panelRect.height() > 0
        && outputRect.intersects(panelRect)) {
        const QPointF panelCenter = panelRect.center();
        const QPointF outputCenter = outputRect.center();
        if (panelCenter.x() >= outputCenter.x()) {
            const qreal right = panelRect.left() - 18;
            if (right > area.left() + 160)
                area.setRight(qMin(area.right(), right));
        } else {
            const qreal left = panelRect.right() + 18;
            if (left < area.right() - 160)
                area.setLeft(qMax(area.left(), left));
        }
        if (panelCenter.y() >= outputCenter.y()) {
            const qreal bottom = panelRect.top() - 18;
            if (bottom > area.top() + 120)
                area.setBottom(qMin(area.bottom(), bottom));
        } else {
            const qreal top = panelRect.bottom() + 18;
            if (top < area.bottom() - 120)
                area.setTop(qMax(area.top(), top));
        }
    }
    return area;
}

QList<PortalWindowModel::Entry> PortalManager::buildEntries(const QRectF &outputRect) const
{
    QList<PortalWindowModel::Entry> entries;
    if (!m_server || !m_server->desktop())
        return entries;

    auto *desktop = m_server->desktop();
    const auto &windows = desktop->windows()->objects();
    QList<SurfaceWrapper *> candidates;
    for (SurfaceWrapper *wrapper : windows) {
        if (!wrapper || !wrapper->surface() || !wrapper->surface()->mapped())
            continue;
        if (wrapper->type() != SurfaceWrapper::Type::XdgToplevel
            && wrapper->type() != SurfaceWrapper::Type::XWayland) {
            continue;
        }
        if (wrapper->isMinimized() || wrapper->skipSwitcher() || wrapper->skipMutiTaskView())
            continue;
        if (!wrapper->isVisible())
            continue;
        const QRectF geometry = wrapper->geometry();
        if (!geometry.isValid() || geometry.width() < 2 || geometry.height() < 2)
            continue;
        if (!geometry.intersects(outputRect))
            continue;
        candidates.append(wrapper);
    }
    if (candidates.isEmpty())
        return entries;

    const QRectF area = layoutArea(outputRect, m_panelRect);
    if (area.width() < 10 || area.height() < 10)
        return entries;

    const int count = candidates.size();
    int bestColumns = 1;
    qreal bestScore = -1;
    for (int columns = 1; columns <= count; ++columns) {
        const int rows = (count + columns - 1) / columns;
        const qreal cellWidth = area.width() / columns;
        const qreal cellHeight = area.height() / rows;
        const qreal score = qMin(cellWidth, cellHeight * 1.25);
        if (score > bestScore) {
            bestScore = score;
            bestColumns = columns;
        }
    }
    const int rows = (count + bestColumns - 1) / bestColumns;
    const qreal cellWidth = area.width() / bestColumns;
    const qreal cellHeight = area.height() / rows;
    const qreal gap = 14.0;

    const QPointF outputOrigin = outputRect.topLeft();
    for (int i = 0; i < count; ++i) {
        SurfaceWrapper *wrapper = candidates.at(i);
        const QRectF globalGeometry = wrapper->geometry();
        const QRectF localGeometry(globalGeometry.topLeft() - outputOrigin, globalGeometry.size());

        const int column = i % bestColumns;
        const int row = i / bestColumns;
        const QRectF cell(area.left() + column * cellWidth + gap / 2,
                          area.top() + row * cellHeight + gap / 2,
                          cellWidth - gap, cellHeight - gap);
        const qreal aspect = qBound(0.2, wrapper->width() / qMax(1.0, wrapper->height()), 5.0);
        qreal tileWidth = cell.width();
        qreal tileHeight = tileWidth / aspect;
        if (tileHeight > cell.height()) {
            tileHeight = cell.height();
            tileWidth = tileHeight * aspect;
        }
        const QRectF tile(cell.center().x() - tileWidth / 2,
                          cell.center().y() - tileHeight / 2, tileWidth, tileHeight);

        PortalWindowModel::Entry entry;
        entry.wrapper = wrapper;
        entry.originalGeometry = localGeometry;
        entry.tileGeometry = tile;
        entry.uuid = uuidFor(wrapper);
        entry.title = wrapper->shellSurface() ? wrapper->shellSurface()->title() : QString();
        entry.appId = wrapper->appId();
        entries.append(entry);
    }
    return entries;
}

bool PortalManager::BeginPortal(int x, int y, int width, int height)
{
    if (!m_server)
        return false;
    if (!m_server->desktop())
        return false;

    WSeat *seat = m_dragSeat;
    wlr_drag *drag = (seat && seat->handle()) ? seat->handle()->drag : nullptr;
    if (!drag)
        return false;

    auto *root = m_server->rootSurfaceContainer();
    Output *output = root ? root->cursorOutput() : nullptr;
    if (!output && root)
        output = root->primaryOutput();
    if (!output)
        return false;

    const QRectF outputRect = output->geometry();
    const QRectF panelRect(x, y, width, height);
    QList<PortalWindowModel::Entry> entries;
    {
        const QRectF savedPanel = m_panelRect;
        const_cast<PortalManager *>(this)->m_panelRect = panelRect;
        entries = buildEntries(outputRect);
        const_cast<PortalManager *>(this)->m_panelRect = savedPanel;
    }
    if (entries.isEmpty())
        return false;

    if (m_active) {
        m_panelRect = panelRect;
        return true;
    }

    if (m_overlay) {
        m_overlay->deleteLater();
        m_overlay.clear();
    }

    m_outputRect = outputRect;
    m_panelRect = panelRect;
    m_activeSeat = seat;
    m_focusSurface.clear();
    m_focusWrapper.clear();
    m_pendingDropUuid.clear();
    m_pendingDropAccepted = false;
    m_hoveredUuid.clear();
    m_hoveredIndex = -1;
    m_closeGeneration++;

    m_model->resetEntries(entries);

    if (auto *engine = m_server->qmlEngine()) {
        m_overlay = engine->createPortalOverview(root, this);
        if (m_overlay) {
            m_overlay->setZ(RootSurfaceContainer::MultitaskviewZOrder);
            m_overlay->setPosition(m_outputRect.topLeft());
            m_overlay->setSize(m_outputRect.size());
        }
    }

    m_active = true;
    Q_EMIT activeChanged();
    Q_EMIT hoveredIndexChanged();
    qCDebug(lcTlCore) << "Portal opened with" << entries.size() << "windows";
    return true;
}

void PortalManager::CancelPortal()
{
    if (!m_active)
        return;
    closePortal(true, true, QString(), false, true);
}

QList<PortalWindowInfo> PortalManager::ListWindows()
{
    QList<PortalWindowInfo> result;
    if (!m_server || !m_server->desktop())
        return result;

    auto fillInfo = [this, &result](SurfaceWrapper *wrapper) {
        if (!wrapper)
            return;
        PortalWindowInfo info;
        info.uuid = uuidFor(wrapper);
        info.title = wrapper->shellSurface() ? wrapper->shellSurface()->title() : QString();
        info.appId = wrapper->appId();
        const QRectF geometry = wrapper->geometry();
        info.x = int(geometry.x());
        info.y = int(geometry.y());
        info.width = int(geometry.width());
        info.height = int(geometry.height());
        result.append(info);
    };

    if (m_active) {
        for (const auto &entry : m_model->entries()) {
            if (entry.wrapper)
                fillInfo(entry.wrapper);
        }
        return result;
    }

    for (SurfaceWrapper *wrapper : m_server->desktop()->windows()->objects()) {
        if (!wrapper || !wrapper->surface() || !wrapper->surface()->mapped())
            continue;
        if (wrapper->type() != SurfaceWrapper::Type::XdgToplevel
            && wrapper->type() != SurfaceWrapper::Type::XWayland) {
            continue;
        }
        if (wrapper->isMinimized() || wrapper->skipSwitcher())
            continue;
        fillInfo(wrapper);
    }
    return result;
}

QList<PortalWindowInfo> PortalManager::GetLayout()
{
    QList<PortalWindowInfo> result;
    if (!m_active)
        return result;
    const QPointF origin = m_outputRect.topLeft();
    for (const auto &entry : m_model->entries()) {
        PortalWindowInfo info;
        info.uuid = entry.uuid;
        info.title = entry.title;
        info.appId = entry.appId;
        const QRectF tile = entry.tileGeometry.translated(origin);
        info.x = int(tile.x());
        info.y = int(tile.y());
        info.width = int(tile.width());
        info.height = int(tile.height());
        result.append(info);
    }
    return result;
}

void PortalManager::updateHover(WSeat *seat, const QPointF &globalPos, uint32_t timestamp)
{
    if (!m_active || !seat || !seat->handle())
        return;

    const QPointF local = globalPos - m_outputRect.topLeft();
    int index = -1;
    const auto &entries = m_model->entries();
    for (int i = 0; i < entries.size(); ++i) {
        if (entries.at(i).tileGeometry.contains(local)) {
            index = i;
            break;
        }
    }
    if (m_hoveredIndex != index) {
        m_hoveredIndex = index;
        Q_EMIT hoveredIndexChanged();
    }

    if (index < 0) {
        m_hoveredUuid.clear();
        clearDragFocus();
        return;
    }

    const auto &entry = entries.at(index);
    m_hoveredUuid = entry.uuid;
    SurfaceWrapper *wrapper = entry.wrapper;
    if (!wrapper || !wrapper->surface() || !wrapper->surface()->handle()) {
        clearDragFocus();
        return;
    }

    const QRectF tile = entry.tileGeometry;
    const qreal nx = qBound(0.0, (local.x() - tile.x()) / qMax(1.0, tile.width()), 1.0);
    const qreal ny = qBound(0.0, (local.y() - tile.y()) / qMax(1.0, tile.height()), 1.0);
    const QPointF wrapperPoint(nx * wrapper->width(), ny * wrapper->height());
    const QPointF surfacePoint = wrapperPoint - wrapper->mapFromSurface(QPointF(0, 0));

    auto *targetSurface = wrapper->surface();
    if (m_focusSurface != targetSurface) {
        clearDragFocus();
        wlr_seat_pointer_notify_enter(seat->handle(), targetSurface->handle(),
                                      surfacePoint.x(), surfacePoint.y());
        m_focusSurface = targetSurface;
        m_focusWrapper = wrapper;
    }
    if (m_focusSurface == targetSurface) {
        wlr_seat_pointer_notify_motion(seat->handle(), timestamp,
                                       surfacePoint.x(), surfacePoint.y());
    }
}

void PortalManager::clearDragFocus()
{
    auto *seat = m_activeSeat ? m_activeSeat.data() : m_dragSeat.data();
    if (m_focusSurface && seat && seat->handle() && seat->handle()->drag) {
        wlr_seat_pointer_notify_clear_focus(seat->handle());
    }
    m_focusSurface.clear();
    m_focusWrapper.clear();
}

void PortalManager::releaseDrop(WSeat *seat, uint32_t timestamp)
{
    if (!seat || !seat->handle())
        return;
    auto *drag = seat->handle()->drag;
    if (!drag)
        return;

    if (m_hoveredIndex >= 0 && m_hoveredIndex < m_model->entries().size()) {
        m_pendingDropUuid = m_model->entries().at(m_hoveredIndex).uuid;
    } else {
        m_pendingDropUuid.clear();
    }
    m_pendingDropAccepted = drag->focus && drag->focus_client && drag->source
        && drag->source->accepted
        && drag->source->current_dnd_action != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;

    wlr_seat_pointer_notify_button(seat->handle(), timestamp,
                                   WCursor::toNativeButton(Qt::LeftButton),
                                   WL_POINTER_BUTTON_STATE_RELEASED);
}

bool PortalManager::handleInputEvent(WSeat *seat, QInputEvent *event)
{
    if (!m_active || !seat || !event)
        return false;
    if (m_activeSeat && seat != m_activeSeat)
        return false;

    const uint32_t timestamp = uint32_t(event->timestamp());
    switch (event->type()) {
    case QEvent::MouseMove:
    case QEvent::HoverMove: {
        QPointF pos;
        if (seat->cursor())
            pos = seat->cursor()->position();
        if (auto *pe = dynamic_cast<QSinglePointEvent *>(event))
            pos = pe->globalPosition();
        updateHover(seat, pos, timestamp);
        return true;
    }
    case QEvent::MouseButtonPress:
        return true;
    case QEvent::MouseButtonRelease: {
        auto *me = static_cast<QMouseEvent *>(event);
        if (seat->cursor())
            updateHover(seat, seat->cursor()->position(), timestamp);
        if (me->button() == Qt::LeftButton)
            releaseDrop(seat, timestamp);
        return true;
    }
    case QEvent::KeyPress: {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (ke->key() == Qt::Key_Escape) {
            CancelPortal();
            return true;
        }
        break;
    }
    case QEvent::Wheel:
    case QEvent::HoverEnter:
    case QEvent::HoverLeave:
        return true;
    default:
        break;
    }
    return false;
}

void PortalManager::closePortal(bool emitClosed, bool emitDropped, const QString &dropUuid,
                                bool accepted, bool clearFocus)
{
    if (!m_active)
        return;

    if (clearFocus)
        clearDragFocus();
    else {
        m_focusSurface.clear();
        m_focusWrapper.clear();
    }

    m_active = false;
    m_activeSeat.clear();
    m_hoveredUuid.clear();
    m_hoveredIndex = -1;
    const int generation = ++m_closeGeneration;

    if (m_overlay) {
        QQuickItem *overlay = m_overlay;
        overlay->setProperty("expanded", false);
        const qreal speed = m_server ? qBound<qreal>(0.25, m_server->animationSpeed(), 4.0) : 1.0;
        const int delay = m_server && m_server->noAnimation() ? 0 : int(320 * speed) + 40;
        QTimer::singleShot(delay, this, [this, overlay, generation]() {
            if (generation == m_closeGeneration) {
                if (overlay)
                    overlay->deleteLater();
                if (m_overlay == overlay)
                    m_overlay.clear();
                m_model->resetEntries({});
            }
        });
    } else {
        m_model->resetEntries({});
    }

    Q_EMIT hoveredIndexChanged();
    Q_EMIT activeChanged();
    if (emitDropped)
        emitDbusSignal(QStringLiteral("PortalDropped"), { dropUuid, accepted });
    if (emitClosed)
        emitDbusSignal(QStringLiteral("PortalClosed"));
    qCDebug(lcTlCore) << "Portal closed";
}
