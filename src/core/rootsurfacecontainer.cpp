// Copyright (C) 2024-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "rootsurfacecontainer.h"
#include "session/session.h"

#include "common/treelandlogging.h"
#include "output/output.h"
#include "output/outputmanager.h"
#include "core/waylandserver.h"
#include "placement/placement.h"
#include "seat/seatmanager.h"
#include "surface/surfacewrapper.h"
#include "treelanduserconfig.hpp"
#include "dconfig/effectlevel.h"
#include "workspace/workspace.h"

#include <wcursor.h>
#include <woutput.h>
#include <wscoplistener.h>
#include <woutputitem.h>
#include <woutputlayout.h>
#include <wxdgpopupsurface.h>
#include <wxdgtoplevelsurface.h>
#include <wseat.h>
#include <winputdevice.h>

#include <QDateTime>
#include <QQuickWindow>

#include <cmath>
#include <functional>

WAYLIB_SERVER_USE_NAMESPACE

namespace {

bool windowRectsOverlap(const QRectF &a, const QRectF &b)
{
    const qreal width = std::min(a.right(), b.right()) - std::max(a.left(), b.left());
    const qreal height = std::min(a.bottom(), b.bottom()) - std::max(a.top(), b.top());
    return width > 0.5 && height > 0.5;
}

qreal windowRectsOverlapArea(const QRectF &a, const QRectF &b)
{
    const qreal width = std::max<qreal>(0.0, std::min(a.right(), b.right()) - std::max(a.left(), b.left()));
    const qreal height = std::max<qreal>(0.0, std::min(a.bottom(), b.bottom()) - std::max(a.top(), b.top()));
    return width * height;
}

bool windowSlideBackEnabled()
{
    auto *server = WaylandServer::instance();
    return server && server->isEffectEnabled(server->config(), EffectLevel::WindowSlideBack);
}

bool windowSlideFrontEnabled()
{
    // The two slide modes are mutually exclusive; slide back wins if both
    // configuration bits are somehow enabled at once.
    if (windowSlideBackEnabled())
        return false;
    auto *server = WaylandServer::instance();
    return server && server->isEffectEnabled(server->config(), EffectLevel::WindowSlideFront);
}

bool windowSlideEffectEnabled()
{
    auto *server = WaylandServer::instance();
    return server
        && (server->isEffectEnabled(server->config(), EffectLevel::WindowSlideBack)
            || server->isEffectEnabled(server->config(), EffectLevel::WindowSlideFront));
}

bool windowStackedAvoidanceEnabled()
{
    auto *server = WaylandServer::instance();
    return server && !windowSlideEffectEnabled()
        && server->isEffectEnabled(server->config(), EffectLevel::WindowStackedAvoidance);
}

bool windowCollisionPushEnabled()
{
    auto *server = WaylandServer::instance();
    return server && !windowSlideEffectEnabled()
        && server->isEffectEnabled(server->config(), EffectLevel::WindowCollisionPush);
}

bool isNormalAvoidanceWindow(SurfaceWrapper *surface)
{
    if (!surface || !surface->shellSurface())
        return false;
    const auto type = surface->type();
    if (type != SurfaceWrapper::Type::XdgToplevel && type != SurfaceWrapper::Type::XWayland)
        return false;
    // Normal free-floating windows plus half-screen and quarter-screen tiled
    // windows participate in avoidance and slide effects.
    return surface->isNormal() || surface->isTiling();
}

bool isWindowAvoidanceCandidate(SurfaceWrapper *surface, SurfaceWrapper *active,
                                Output *activeOutput, int currentWorkspace)
{
    if (!surface || surface == active || !isNormalAvoidanceWindow(surface))
        return false;
    if (surface->isXWaylandBypassManager() || surface->isMinimized())
        return false;
    if (surface->isInputPopupLike() || surface->isIMCandidatePanel() || surface->isSnapMask())
        return false;
    if (surface->workspaceId() != -1 && currentWorkspace >= 0
        && !surface->showOnWorkspace(currentWorkspace))
        return false;
    if (activeOutput && surface->ownsOutput() && surface->ownsOutput() != activeOutput)
        return false;
    if (surface->isAnimationRunning() || surface->isWindowAnimationRunning())
        return false;
    return true;
}

struct AvoidanceCost
{
    qreal movedOverlap = 0;
    qreal revealedOverlap = 0;
    qreal obstacleOverlap = 0;
    qreal movement = 0;
    qreal preference = 0;
};

int compareAvoidanceValue(qreal a, qreal b, qreal epsilon = 0.5)
{
    if (a < b - epsilon)
        return -1;
    if (a > b + epsilon)
        return 1;
    return 0;
}

int compareAvoidanceCost(const AvoidanceCost &a, const AvoidanceCost &b)
{
    if (int c = compareAvoidanceValue(a.movedOverlap, b.movedOverlap))
        return c;
    if (int c = compareAvoidanceValue(a.revealedOverlap, b.revealedOverlap))
        return c;
    if (int c = compareAvoidanceValue(a.obstacleOverlap, b.obstacleOverlap))
        return c;
    if (int c = compareAvoidanceValue(a.movement, b.movement))
        return c;
    return compareAvoidanceValue(a.preference, b.preference, 0.25);
}

bool avoidanceCostBetter(const AvoidanceCost &a, const AvoidanceCost &b)
{
    return compareAvoidanceCost(a, b) < 0;
}

bool avoidanceCostCanBeat(const AvoidanceCost &partial, const AvoidanceCost &best)
{
    int c = compareAvoidanceValue(partial.movedOverlap, best.movedOverlap);
    if (c > 0)
        return false;
    if (c < 0)
        return true;
    c = compareAvoidanceValue(partial.revealedOverlap, best.revealedOverlap);
    if (c > 0)
        return false;
    if (c < 0)
        return true;
    c = compareAvoidanceValue(partial.obstacleOverlap, best.obstacleOverlap);
    if (c > 0)
        return false;
    if (c < 0)
        return true;
    c = compareAvoidanceValue(partial.movement, best.movement);
    if (c > 0)
        return false;
    if (c < 0)
        return true;
    return partial.preference <= best.preference + 0.25;
}

AvoidanceCost addAvoidanceCost(const AvoidanceCost &a, const AvoidanceCost &b)
{
    return { a.movedOverlap + b.movedOverlap,
             a.revealedOverlap + b.revealedOverlap,
             a.obstacleOverlap + b.obstacleOverlap,
             a.movement + b.movement,
             a.preference + b.preference };
}

struct AvoidanceCandidate
{
    QRectF rect;
    AvoidanceCost local;
};

struct AvoidancePlan
{
    QList<QRectF> targets;
    AvoidanceCost cost;
    bool valid = false;
};

AvoidancePlan planAvoidanceSetOnce(const QRectF &area, const QList<QRectF> &revealed,
                                   const QList<QRectF> &obstacles,
                                   const QList<QRectF> &movers, qreal gap)
{
    const int count = movers.size();
    if (count == 0 || !area.isValid() || area.isEmpty())
        return {};

    QRectF revealedUnion;
    for (const QRectF &rect : revealed)
        revealedUnion = revealedUnion.isNull() ? rect : revealedUnion.united(rect);

    constexpr int nodeBudget = 8000;
    constexpr int candidateCap = 96;
    constexpr int beamWidth = 32;

    auto clampInsideArea = [&area](int index, const QList<QRectF> &originals, QPointF pos) {
        const QSizeF size = originals.at(index).size();
        if (size.width() <= area.width())
            pos.setX(qBound(area.left(), pos.x(), area.right() - size.width()));
        else
            pos.setX(area.left());
        if (size.height() <= area.height())
            pos.setY(qBound(area.top(), pos.y(), area.bottom() - size.height()));
        else
            pos.setY(area.top());
        pos.setX(std::round(pos.x()));
        pos.setY(std::round(pos.y()));
        return QRectF(pos, size);
    };

    QList<QList<AvoidanceCandidate>> candidates(count);
    for (int i = 0; i < count; ++i) {
        const QRectF original = movers.at(i);
        const qreal width = original.width();
        const qreal height = original.height();
        QList<qreal> xs;
        QList<qreal> ys;
        auto addX = [&](qreal x) {
            if (width <= area.width())
                x = qBound(area.left(), x, area.right() - width);
            else
                x = area.left();
            xs.append(std::round(x));
        };
        auto addY = [&](qreal y) {
            if (height <= area.height())
                y = qBound(area.top(), y, area.bottom() - height);
            else
                y = area.top();
            ys.append(std::round(y));
        };
        for (qreal fraction : { 0.0, 0.5, 1.0 }) {
            addX(area.left() + (area.width() - width) * fraction);
            addY(area.top() + (area.height() - height) * fraction);
        }
        for (const QRectF &rect : revealed) {
            addX(rect.left() - gap - width);
            addX(rect.right() + gap);
            addX(rect.left());
            addX(rect.right() - width);
            addX(rect.center().x() - width / 2);
            addY(rect.top() - gap - height);
            addY(rect.bottom() + gap);
            addY(rect.top());
            addY(rect.bottom() - height);
            addY(rect.center().y() - height / 2);
        }
        for (const QRectF &rect : obstacles) {
            addX(rect.left() - gap - width);
            addX(rect.right() + gap);
            addX(rect.left());
            addX(rect.right() - width);
            addY(rect.top() - gap - height);
            addY(rect.bottom() + gap);
            addY(rect.top());
            addY(rect.bottom() - height);
        }
        for (int j = 0; j < count; ++j) {
            if (j == i)
                continue;
            const QRectF &other = movers.at(j);
            addX(other.left() - gap - width);
            addX(other.right() + gap);
            addX(other.left());
            addX(other.right() - width);
            addY(other.top() - gap - height);
            addY(other.bottom() + gap);
            addY(other.top());
            addY(other.bottom() - height);
        }
        auto sortUnique = [](QList<qreal> values) {
            std::sort(values.begin(), values.end());
            values.erase(std::unique(values.begin(), values.end(),
                                     [](qreal a, qreal b) { return std::abs(a - b) < 0.5; }),
                         values.end());
            return values;
        };
        xs = sortUnique(xs);
        ys = sortUnique(ys);

        const QPointF centerDelta =
            original.center() - (revealedUnion.isNull() ? original.center() : revealedUnion.center());
        const int preferredAxis = std::abs(centerDelta.x()) >= std::abs(centerDelta.y()) ? 0 : 1;
        const qreal preferredSign =
            preferredAxis == 0 ? (centerDelta.x() >= 0 ? 1.0 : -1.0)
                               : (centerDelta.y() >= 0 ? 1.0 : -1.0);

        QList<AvoidanceCandidate> list;
        for (qreal x : xs) {
            for (qreal y : ys) {
                const QRectF rect = clampInsideArea(i, movers, QPointF(x, y));
                if (std::abs(rect.left() - original.left()) < 0.5
                    && std::abs(rect.top() - original.top()) < 0.5) {
                    continue;
                }
                qreal revealedOverlap = 0;
                qreal obstacleOverlap = 0;
                for (const QRectF &revealedRect : revealed)
                    revealedOverlap += windowRectsOverlapArea(rect, revealedRect);
                for (const QRectF &obstacle : obstacles)
                    obstacleOverlap += windowRectsOverlapArea(rect, obstacle);
                const qreal dx = rect.left() - original.left();
                const qreal dy = rect.top() - original.top();
                const qreal movement = std::abs(dx) + std::abs(dy);
                const int axis = std::abs(dx) >= std::abs(dy) ? 0 : 1;
                const qreal sign = axis == 0 ? (dx >= 0 ? 1.0 : -1.0) : (dy >= 0 ? 1.0 : -1.0);
                qreal preference = (axis == preferredAxis && sign == preferredSign) ? 0.0 : 1.0;
                if (axis != preferredAxis)
                    preference += 0.1;
                AvoidanceCandidate candidate;
                candidate.rect = rect;
                candidate.local = { 0, revealedOverlap, obstacleOverlap, movement, preference };
                list.append(candidate);
            }
        }
        std::sort(list.begin(), list.end(), [](const AvoidanceCandidate &a, const AvoidanceCandidate &b) {
            return avoidanceCostBetter(a.local, b.local);
        });
        QList<AvoidanceCandidate> unique;
        for (const AvoidanceCandidate &candidate : list) {
            bool duplicate = false;
            for (const AvoidanceCandidate &kept : unique) {
                if (std::abs(kept.rect.left() - candidate.rect.left()) < 0.5
                    && std::abs(kept.rect.top() - candidate.rect.top()) < 0.5) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                unique.append(candidate);
            if (unique.size() >= candidateCap)
                break;
        }
        if (unique.isEmpty()) {
            // A window that fills the whole area has no other position.
            AvoidanceCandidate candidate;
            candidate.rect = original;
            qreal revealedOverlap = 0;
            qreal obstacleOverlap = 0;
            for (const QRectF &revealedRect : revealed)
                revealedOverlap += windowRectsOverlapArea(original, revealedRect);
            for (const QRectF &obstacle : obstacles)
                obstacleOverlap += windowRectsOverlapArea(original, obstacle);
            candidate.local = { 0, revealedOverlap, obstacleOverlap, 0, 0 };
            unique.append(candidate);
        }
        candidates[i] = unique;
    }

    QList<int> order;
    for (int i = 0; i < count; ++i)
        order.append(i);
    auto zeroOverlapCount = [&candidates](int index) {
        int result = 0;
        for (const AvoidanceCandidate &candidate : candidates.at(index)) {
            if (candidate.local.revealedOverlap <= 0.5
                && candidate.local.obstacleOverlap <= 0.5) {
                ++result;
            }
        }
        return result;
    };
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        const int zeroA = zeroOverlapCount(a);
        const int zeroB = zeroOverlapCount(b);
        if (zeroA != zeroB)
            return zeroA < zeroB;
        return movers.at(a).width() * movers.at(a).height()
            > movers.at(b).width() * movers.at(b).height();
    });

    struct BeamState
    {
        QList<QRectF> rects;
        AvoidanceCost cost;
    };

    QList<QRectF> bestRects;
    AvoidanceCost bestCost;
    bool hasBest = false;

    if (count <= 4) {
        QList<QRectF> chosen(count);
        int nodes = 0;
        std::function<void(int, const AvoidanceCost &)> dfs =
            [&](int depth, const AvoidanceCost &cost) {
                if (nodes++ > nodeBudget)
                    return;
                if (depth == count) {
                    if (!hasBest || avoidanceCostBetter(cost, bestCost)) {
                        bestCost = cost;
                        bestRects = chosen;
                        hasBest = true;
                    }
                    return;
                }
                const int index = order.at(depth);
                for (const AvoidanceCandidate &candidate : candidates.at(index)) {
                    if (nodes > nodeBudget)
                        return;
                    AvoidanceCost add = candidate.local;
                    for (int placed = 0; placed < depth; ++placed) {
                        const int otherIndex = order.at(placed);
                        add.movedOverlap += windowRectsOverlapArea(candidate.rect,
                                                                  chosen.at(otherIndex));
                    }
                    const AvoidanceCost next = addAvoidanceCost(cost, add);
                    if (hasBest && !avoidanceCostCanBeat(next, bestCost))
                        continue;
                    chosen[index] = candidate.rect;
                    dfs(depth + 1, next);
                }
            };
        dfs(0, AvoidanceCost{});
    } else {
        QList<BeamState> beam;
        beam.append(BeamState{});
        for (int depth = 0; depth < count; ++depth) {
            const int index = order.at(depth);
            QList<BeamState> next;
            for (const BeamState &state : beam) {
                for (const AvoidanceCandidate &candidate : candidates.at(index)) {
                    AvoidanceCost add = candidate.local;
                    for (const QRectF &placed : state.rects)
                        add.movedOverlap += windowRectsOverlapArea(candidate.rect, placed);
                    BeamState expanded;
                    expanded.rects = state.rects;
                    expanded.rects.append(candidate.rect);
                    expanded.cost = addAvoidanceCost(state.cost, add);
                    next.append(std::move(expanded));
                }
            }
            std::sort(next.begin(), next.end(), [](const BeamState &a, const BeamState &b) {
                return avoidanceCostBetter(a.cost, b.cost);
            });
            if (next.size() > beamWidth)
                next.resize(beamWidth);
            beam = std::move(next);
        }
        if (!beam.isEmpty()) {
            const BeamState &best = beam.constFirst();
            bestRects.resize(count);
            for (int depth = 0; depth < count; ++depth)
                bestRects[order.at(depth)] = best.rects.at(depth);
            bestCost = best.cost;
            hasBest = true;
        }
    }

    if (!hasBest)
        return {};
    AvoidancePlan plan;
    plan.targets = bestRects;
    plan.cost = bestCost;
    plan.valid = true;
    return plan;
}

AvoidancePlan planAvoidanceTargets(const QRectF &area, const QList<QRectF> &revealed,
                                   const QList<QRectF> &obstacles,
                                   const QList<QRectF> &movers, qreal gap)
{
    AvoidancePlan plan = planAvoidanceSetOnce(area, revealed, obstacles, movers, gap);
    const bool perfect = plan.valid && plan.cost.movedOverlap <= 0.5
        && plan.cost.revealedOverlap <= 0.5 && plan.cost.obstacleOverlap <= 0.5;
    if (perfect || gap <= 0.0)
        return plan;

    AvoidancePlan packed = planAvoidanceSetOnce(area, revealed, obstacles, movers, 0.0);
    if (!packed.valid)
        return plan;
    if (!plan.valid)
        return packed;
    if (compareAvoidanceValue(packed.cost.movedOverlap, plan.cost.movedOverlap) < 0
        || (compareAvoidanceValue(packed.cost.movedOverlap, plan.cost.movedOverlap) == 0
            && compareAvoidanceValue(packed.cost.revealedOverlap, plan.cost.revealedOverlap) < 0)
        || (compareAvoidanceValue(packed.cost.movedOverlap, plan.cost.movedOverlap) == 0
            && compareAvoidanceValue(packed.cost.revealedOverlap, plan.cost.revealedOverlap) == 0
            && compareAvoidanceValue(packed.cost.obstacleOverlap, plan.cost.obstacleOverlap) < 0)) {
        return packed;
    }
    return plan;
}

QRectF avoidanceWorkArea(SurfaceWrapper *surface)
{
    if (!surface)
        return {};
    Output *output = surface->ownsOutput();
    if (!output && WaylandServer::instance()) {
        if (auto *root = WaylandServer::instance()->rootContainer())
            output = root->outputAt(surface->geometry().center());
    }
    if (!output)
        return {};
    const QRectF area = output->validGeometry();
    return area.isValid() && !area.isEmpty() ? area : QRectF();
}

}

OutputListModel::OutputListModel(QObject *parent)
    : ObjectListModel("output", parent)
{
}

RootSurfaceContainer::RootSurfaceContainer(QQuickItem *parent)
    : SurfaceContainer(parent)
    , m_outputModel(new OutputListModel(this))
    , m_cursor(new WCursor(this))
{
    m_cursor->setEventWindow(window());
}

RootSurfaceContainer::~RootSurfaceContainer()
{
    // Clean up per-seat containers
    qDeleteAll(m_seatContainers);
    m_seatContainers.clear();
}

void RootSurfaceContainer::init(WServer *server)
{
    m_outputLayout = new WOutputLayout(server);
    m_cursor->setLayout(m_outputLayout);
    connect(m_outputLayout, &WOutputLayout::implicitWidthChanged, this, [this] {
        const auto width = m_outputLayout->implicitWidth();
        window()->setWidth(width);
        setWidth(width);
    });

    connect(m_outputLayout, &WOutputLayout::implicitHeightChanged, this, [this] {
        const auto height = m_outputLayout->implicitHeight();
        window()->setHeight(height);
        setHeight(height);
    });

    // Listen on the native wlr_output_layout change signal (fires on add,
    // remove, reposition and commit-triggered reconfiguration), matching the
    // baseline qw_output_layout::notify_change wiring.
    m_outputLayoutListenerOwner = std::make_unique<WListenerOwner>();
    m_outputLayout->listeners(m_outputLayoutListenerOwner.get())->add(
        &m_outputLayout->handle()->events.change, this, [this] {
        for (auto output : std::as_const(outputs())) {
            output->updatePositionFromLayout();
        }
        ensureCursorVisible();
        // The layout may have moved/removed the output under the cursor, so
        // refresh the cache even without a cursor motion event.
        updateCursorOutput();
    });

    m_dragSurfaceItem = new WSurfaceItem(window()->contentItem());
    m_dragSurfaceItem->setZ(
        static_cast<std::underlying_type_t<WOutputLayout::Layer>>(WOutputLayout::Layer::Cursor)
        - 1);
    m_dragSurfaceItem->setFlags(WSurfaceItem::DontCacheLastBuffer);
    // There is no drag icon outside an active drag.  Keeping the item hidden
    // until a drag surface is attached also gives Qt Quick a visibility change
    // to damage the area when the icon goes away.
    m_dragSurfaceItem->setVisible(false);

    QObject::connect(m_cursor, &WCursor::positionChanged, this, [this] {
        if (m_dragSurfaceItem->surface())
            m_dragSurfaceItem->setPosition(m_cursor->position());
        updateCursorOutput();
    });

    QObject::connect(m_cursor, &WCursor::requestedDragSurfaceChanged, this, [this] {
        auto *surface = m_cursor->requestedDragSurface();
        // Show the item before attaching the surface so the first commit can
        // size it, and hide it before detaching so the vacated area is damaged
        // even if the source kept its icon wl_surface alive.
        m_dragSurfaceItem->setVisible(surface != nullptr);
        m_dragSurfaceItem->setSurface(surface);
    });

    setupSeatManagement();
}

SurfaceWrapper *RootSurfaceContainer::getSurface(WSurface *surface) const
{
    const auto surfaces = this->surfaces();
    for (const auto &wrapper : surfaces) {
        if (wrapper->surface() == surface)
            return wrapper;
    }
    return nullptr;
}

SurfaceWrapper *RootSurfaceContainer::getSurface(WToplevelSurface *surface) const
{
    const auto surfaces = this->surfaces();
    for (const auto &wrapper : surfaces) {
        if (wrapper->shellSurface() == surface)
            return wrapper;
    }
    return nullptr;
}

void RootSurfaceContainer::destroyForSurface(SurfaceWrapper *wrapper)
{
    // Clean up per-seat state for this surface
    for (auto *container : std::as_const(m_seatContainers)) {
        container->surfaceDestroyed(wrapper);
    }

    wrapper->destroy();
}

void RootSurfaceContainer::addOutput(Output *output)
{
    addOutput(output, true);
}

void RootSurfaceContainer::addOutput(Output *output, bool addToLayout)
{
    m_outputModel->addObject(output);
    if (addToLayout) {
        if (auto *native = output->output())
            m_outputLayout->autoAdd(native);
    }

    // Register all outputs (including primary and proxy/copy) to ensure
    // LayerSurfaceContainer is initialized for every active display.
    SurfaceContainer::addOutput(output);

    // Layer surfaces are re-entered by LayerSurfaceContainer::addOutput
    // which calls setOutputs. Skip them here to avoid double re-enter.
    for (auto s : std::as_const(surfaces())) {
        if (s->type() == SurfaceWrapper::Type::Layer)
            continue;
        updateSurfaceOutputs(s, SurfaceWrapper::OutputsUpdateReason::AddOutput);
    }

    // An output that is not part of the desktop is dropped by
    // updateSurfaceOutputs(), and a surface can be left with no output at all
    // until the output joins the desktop. That is not a geometry change, so
    // nothing would recompute the outputs: the surface would keep an empty frame
    // pacing output and freeze forever. Recompute here once the output really is
    // part of the desktop, which also covers the first activation of a newly
    // added output. Keyed on Output and not on WOutput: this is about desktop
    // membership, so DPMS (which only switches the panel) must not trigger it.
    // UniqueConnection keeps one handler per Output however often it is
    // registered again.
    QObject::connect(output,
                     &Output::activeChanged,
                     this,
                     &RootSurfaceContainer::onOutputActiveChanged,
                     Qt::UniqueConnection);
}

void RootSurfaceContainer::onOutputActiveChanged()
{
    // activeChanged() carries no argument, read the new state from the sender.
    // Leaving the desktop keeps the previous behaviour (the lists are cleared
    // only when something recomputes them); joining it is the case that has to
    // heal.
    auto *output = qobject_cast<Output *>(sender());
    if (!output || !output->isActive())
        return;

    // The initial output scan leaves outputs inactive until they are restored, so
    // the first valid geometry of the primary output shows up here. The placement
    // itself happens once: a later activation does not move the pointer.
    placeCursorOnPrimaryOutput();

    // Layer surfaces keep the outputs their OutputLayerSurfaceContainer gave
    // them: updateSurfaceOutputs() intersects their geometry without filtering
    // disabled outputs, so calling it here would put a layer surface back on an
    // output that is still off. Skip them here for the same reason as the loop in
    // addOutput() above.
    for (auto s : std::as_const(surfaces())) {
        if (s->type() == SurfaceWrapper::Type::Layer)
            continue;
        updateSurfaceOutputs(s, SurfaceWrapper::OutputsUpdateReason::EnabledChanged);
    }
}

void RootSurfaceContainer::removeOutput(Output *output)
{
    m_outputModel->removeObject(output);

    // Finish any move/resize that grabbed a surface on this output before its
    // containers are torn down, so the seats still see them (same order as
    // removeBySubContainer()).
    for (auto *container : std::as_const(m_seatContainers)) {
        if (container->moveResizeSurface() &&
            container->moveResizeSurface()->ownsOutput() == output) {
            container->endMoveResize(/*alignLayerPosition=*/false,
                                     SeatSurfaceManager::MoveResizeEnd::Discard);
        }
    }

    // The pointer only moves after startup when the output it sits on goes
    // away: dropping it from the layout snaps the pointer to the nearest edge of
    // the remaining outputs, which is why it has to be centered again.
    auto *native = output->output();
    const bool inLayout = native && m_outputLayout->outputs().contains(native);
    const QPointF cursorPosition = m_cursor->position();
    const bool cursorWasOnOutput = inLayout && output->geometry().contains(cursorPosition);

    // A wrapper that is already invalidated or intentionally off-layout
    // (e.g. mirror or disabled output) has no layout entry to drop.
    if (inLayout)
        m_outputLayout->remove(native);
    SurfaceContainer::removeOutput(output);

    if (!cursorWasOnOutput)
        return;

    auto *seat = WaylandServer::instance()->seat();
    Output *target = m_primaryOutput.data();
    if (!target) {
        for (Output *candidate : std::as_const(m_outputModel->objects())) {
            if (candidate && candidate->isSource()) {
                target = candidate;
                break;
            }
        }
    }
    if (!seat || !target || target->geometry().isEmpty())
        return;

    // The checker variant leaves an active move/resize alone and is rejected
    // while a client holds a pointer constraint.
    seat->setCursorPositionWithChecker(target->geometry().center());
}

void RootSurfaceContainer::beginMoveResize(SurfaceWrapper *surface, Qt::Edges edges)
{
    // Delegate to default seat (seats.first())
    beginMoveResizeForSeat(nullptr, surface, edges, /*overrideCursor=*/true);
}

void RootSurfaceContainer::doMoveResize(const QPointF &incrementPos)
{
    // Delegate to default seat (seats.first())
    doMoveResizeForSeat(nullptr, incrementPos);
}

void RootSurfaceContainer::cancelMoveResize(SurfaceWrapper *surface)
{
    // Check all seat containers
    for (auto *container : std::as_const(m_seatContainers)) {
        if (container->moveResizeSurface() == surface) {
            container->cancelMoveResize(surface);
        }
    }
}

void RootSurfaceContainer::endMoveResize()
{
    endMoveResizeForSeat(nullptr);
}

SurfaceWrapper *RootSurfaceContainer::moveResizeSurface() const
{
    return getMoveResizeSurfaceForSeat(nullptr);
}

bool RootSurfaceContainer::isInMoveResize() const
{
    return isInMoveResizeForSeat(nullptr);
}

bool RootSurfaceContainer::isSurfaceInMoveResize(const SurfaceWrapper *surface) const
{
    if (!surface)
        return false;

    for (auto *container : std::as_const(m_seatContainers)) {
        if (container->moveResizeSurface() == surface)
            return true;
    }
    return false;
}

void RootSurfaceContainer::startMove(SurfaceWrapper *surface)
{
    if (beginMoveResizeForSeat(nullptr, surface, Qt::Edges{}, /*overrideCursor=*/false))
        WaylandServer::instance()->activateSurface(surface);
}

void RootSurfaceContainer::startResize(SurfaceWrapper *surface, Qt::Edges edges)
{
    Q_ASSERT(edges != 0);
    if (!surface || !surface->isResizable())
        return;

    if (!beginMoveResizeForSeat(nullptr, surface, edges, /*overrideCursor=*/true))
        return;

    surface->shellSurface()->setResizeing(true);
    WaylandServer::instance()->activateSurface(surface);
}

void RootSurfaceContainer::addSurface(SurfaceWrapper *)
{
    Q_UNREACHABLE_RETURN();
}

void RootSurfaceContainer::removeSurface(SurfaceWrapper *)
{
    Q_UNREACHABLE_RETURN();
}

void RootSurfaceContainer::addBySubContainer(SurfaceContainer *sub, SurfaceWrapper *surface)
{
    SurfaceContainer::addBySubContainer(sub, surface);

    if (surface->type() != SurfaceWrapper::Type::Layer) {
        // RootSurfaceContainer does not have control over layer surface's position and ownsOutput
        // All things are done in LayerSurfaceContainer

        setupSurfaceRequestHandlers(surface);

        if (!surface->ownsOutput()) {
            Output *output = outputForPopup(surface);
            if (!output) {
                auto *parentSurface = surface->parentSurface();
                output = parentSurface ? parentSurface->ownsOutput() : cursorOutput();
            }
            surface->setOwnsOutput(output ? output : primaryOutput());
        }

        connect(surface, &SurfaceWrapper::geometryChanged, this, [this, surface] {
            updateSurfaceOutputs(surface, SurfaceWrapper::OutputsUpdateReason::GeometryChanged);
        });

        updateSurfaceOutputs(surface, SurfaceWrapper::OutputsUpdateReason::SurfaceAdded);
    }
}

void RootSurfaceContainer::removeBySubContainer(SurfaceContainer *sub, SurfaceWrapper *surface)
{
    // End move/resize for this surface in all containers
    cancelMoveResize(surface);

    if (m_collisionActive == surface) {
        clearCollisionEntries(false, avoidanceContainer());
        m_collisionActive = nullptr;
    }
    m_collisionEntries.removeIf([surface](const AvoidanceEntry &entry) {
        return !entry.surface || entry.surface == surface;
    });

    SurfaceContainer::removeBySubContainer(sub, surface);
}

bool RootSurfaceContainer::filterSurfaceGeometryChanged(SurfaceWrapper *surface,
                                                        QRectF &newGeometry,
                                                        const QRectF &oldGeometry)
{
    // Keep the opposite edge at its position when the drag began.
    auto adjustForResize = [](QRectF &geometry,
                              const QRectF &startGeometry,
                              Qt::Edges edges) {
        if (edges & Qt::RightEdge)
            geometry.moveLeft(startGeometry.left());
        if (edges & Qt::BottomEdge)
            geometry.moveTop(startGeometry.top());
        if (edges & Qt::LeftEdge)
            geometry.moveRight(startGeometry.right());
        if (edges & Qt::TopEdge)
            geometry.moveBottom(startGeometry.bottom());
    };

    // Check all per-seat containers for move/resize state
    for (auto *container : std::as_const(m_seatContainers)) {
        auto &mrState = container->moveResizeState();
        if (mrState.surface == surface) {
            if (mrState.settingPositionFlag) {
                // CRITICAL: Return true ONLY during recursive updates to prevent infinite loops
                Q_ASSERT(newGeometry.size() == oldGeometry.size());
                return true;
            }

            const auto &edges = mrState.edges;
            if (edges != 0) {
                QRectF adjustedGeo = newGeometry;
                adjustForResize(adjustedGeo, mrState.startGeometry, edges);

                if (adjustedGeo.topLeft() != newGeometry.topLeft()) {
                    newGeometry = adjustedGeo;
                    mrState.settingPositionFlag = true;
                    surface->setPosition(newGeometry.topLeft());
                    mrState.settingPositionFlag = false;
                }
                return false;
            }

            // Size changed while moving: re-anchor on the grab point so the
            // window shrinks under the cursor, not into its old corner.
            if (newGeometry.size() != oldGeometry.size()) {
                WSeat *draggingSeat = container->seat();
                if (draggingSeat && draggingSeat->cursor()) {
                    const QPointF aligned = surface->alignToPixelGrid(
                        container->anchoredPosition(draggingSeat->cursor()->position(),
                                                    newGeometry.size()));
                    if (aligned != newGeometry.topLeft()) {
                        newGeometry.moveTopLeft(aligned);
                        mrState.settingPositionFlag = true;
                        surface->setPosition(aligned);
                        mrState.settingPositionFlag = false;
                    }
                }
            }
            return false;
        }
    }

    return false;
}

void RootSurfaceContainer::endInteractiveMoveResize(SurfaceWrapper *surface)
{
    cancelMoveResize(surface);
}

WOutputLayout *RootSurfaceContainer::outputLayout() const
{
    return m_outputLayout;
}

WCursor *RootSurfaceContainer::cursor() const
{
    return m_cursor;
}

Output *RootSurfaceContainer::cursorOutput() const
{
    Q_ASSERT(m_cursor->layout() == m_outputLayout);
    return m_cursorOutput;
}

void RootSurfaceContainer::updateCursorOutput()
{
    Output *output = outputAt(m_cursor->position());
    if (output == m_cursorOutput)
        return;

    m_cursorOutput = output;
    Q_EMIT cursorOutputChanged(output);
}

Output *RootSurfaceContainer::outputAt(const QPointF &pos) const
{
    auto o = wlr_output_layout_output_at(m_outputLayout->handle(), pos.x(), pos.y());
    if (!o)
        return nullptr;

    return WaylandServer::instance()->getOutput(WOutput::fromHandle(o));
}

Output *RootSurfaceContainer::outputForPopup(SurfaceWrapper *surface) const
{
    auto *xdgPopup = qobject_cast<WXdgPopupSurface *>(surface->shellSurface());
    if (!xdgPopup)
        return nullptr;

    SurfaceWrapper *root = surface->parentSurface();
    while (root && root->type() == SurfaceWrapper::Type::XdgPopup)
        root = root->parentSurface();
    if (!root)
        return nullptr;

    if (root->type() == SurfaceWrapper::Type::Layer)
        return root->ownsOutput();

    return outputForAnchor(root->position() + root->mapFromSurface(xdgPopup->getToplevelAnchorPoint()));
}

Output *RootSurfaceContainer::outputForAnchor(const QPointF &globalAnchor) const
{
    if (auto *out = outputAt(globalAnchor))
        return out;

    double lx = 0.0;
    double ly = 0.0;
    wlr_output_layout_closest_point(m_outputLayout->handle(), nullptr,
                                    globalAnchor.x(), globalAnchor.y(), &lx, &ly);
    return outputAt(QPointF(lx, ly));
}

Output *RootSurfaceContainer::primaryOutput() const
{
    return m_primaryOutput;
}

void RootSurfaceContainer::setPrimaryOutput(Output *output)
{
    if (m_primaryOutput != output) {
        m_primaryOutput = output;
        Q_EMIT primaryOutputChanged();
    }

    // The configured primary output is only resolved at the end of the initial
    // output scan, after the first output already became primary, and the call
    // that resolves it may not change the primary at all.
    placeCursorOnPrimaryOutput();
}

const QList<Output *> &RootSurfaceContainer::outputs() const
{
    return m_outputModel->objects();
}

void RootSurfaceContainer::ensureCursorVisible()
{
    // Also covers the first output placement, where the cursor already sits on
    // an output at (100,100).
    placeCursorOnPrimaryOutput();

    const auto cursorPos = m_cursor->position();
    if (wlr_output_layout_output_at(m_outputLayout->handle(), cursorPos.x(), cursorPos.y()))
        return;

    if (m_primaryOutput) {
        WaylandServer::instance()->setCursorPosition(m_primaryOutput->geometry().center());
    }
}

void RootSurfaceContainer::placeCursorOnPrimaryOutput()
{
    // Only the startup placement moves the pointer. Once it sits in the middle of
    // the primary output it stays where the user left it: a primary switch, a
    // geometry change or a newly plugged output does not recenter it afterwards.
    if (m_cursorPlaced || !m_primaryOutput)
        return;

    // Before the initial output scan finishes the primary output is only the
    // first output that reported its config, not the configured one.
    auto *outputManager = WaylandServer::instance()->outputHardware();
    if (!outputManager || !outputManager->initialOutputScanFinished())
        return;

    // The geometry is empty until the output has a mode, so retry on the next
    // layout change or enable instead of marking the cursor as placed.
    const auto geometry = m_primaryOutput->geometry();
    if (geometry.isEmpty())
        return;

    auto *seat = WaylandServer::instance()->seat();
    if (!seat)
        return;

    // The checker variant leaves an active move/resize alone and is rejected
    // while a client holds a pointer constraint.
    if (!seat->setCursorPositionWithChecker(geometry.center()))
        return;

    m_cursorPlaced = true;
}

bool RootSurfaceContainer::isActiveLayoutOutput(const Output *output) const
{
    if (!output || !output->isSource() || !m_outputLayout)
        return false;
    auto *native = output->output();
    return output->isActive() && m_outputLayout->outputs().contains(native);
}

void RootSurfaceContainer::updateSurfaceOutputs(SurfaceWrapper *surface,
                                                SurfaceWrapper::OutputsUpdateReason reason)
{
    QList<WOutput *> outputs;

    const auto &allOutputs = m_outputModel->objects();
    int enabledOutputs = 0;
    QSet<WOutput *> activeOutputs;
    for (auto *output : allOutputs) {
        if (!output->isActive())
            continue;
        ++enabledOutputs;
        activeOutputs.insert(output->output());
    }

    if (surface->type() != SurfaceWrapper::Type::Layer) {
        for (auto *output : m_outputModel->objects()) {
            if (!isActiveLayoutOutput(output))
                continue;

            outputs.append(output->output());
            if (outputs.size() > 1)
                break;
        }

        if (outputs.size() != 1) {
            const QRectF geometry = surface->geometry();
            outputs = m_outputLayout->getIntersectedOutputs(geometry.toRect());
            outputs.removeIf([&activeOutputs](WOutput *output) {
                return !activeOutputs.contains(output);
            });
        }
    } else {
        // Unreachable today: every caller skips layer surfaces (see the loops in
        // addOutput() and onOutputActiveChanged()). This branch has no isActive()
        // filter, so making it reachable needs one first, or a layer surface lands
        // back on an output that is no longer part of the desktop.
        const QRectF geometry = surface->geometry();
        outputs = m_outputLayout->getIntersectedOutputs(geometry.toRect());
    }
    // A new window's initial position is (0,0) before placement, so geometry-based
    // intersection may not include ownsOutput. Add it to keep outputs consistent.
    auto *owns = surface->ownsOutput();
    if (surface->positionAutomatic() && isActiveLayoutOutput(owns)) {
        if (WOutput *ownsOutput = owns->output(); !outputs.contains(ownsOutput))
            outputs.append(ownsOutput);
    }
    surface->noteOutputsUpdate(reason,
                               enabledOutputs,
                               static_cast<int>(allOutputs.size()),
                               static_cast<int>(outputs.size()));
    surface->setOutputs(outputs, /*recordDiagnostics=*/true);

    if (auto *ws = WaylandServer::instance()->workspace())
        ws->updateSurfaceOwnsOutput(surface);
}

void RootSurfaceContainer::ensureSurfaceNormalPositionValid(SurfaceWrapper *surface)
{
    if (surface->type() == SurfaceWrapper::Type::Layer)
        return;

    auto normalGeo = surface->normalGeometry();
    if (normalGeo.size().isEmpty())
        return;

    auto output = surface->ownsOutput();
    if (!output)
        return;

    QList<QRectF> outputRects;
    outputRects.reserve(outputs().size());
    for (auto o : std::as_const(outputs())) {
        if (!isActiveLayoutOutput(o))
            continue;
        outputRects << o->validGeometryForSurface(surface);
    }

    const auto recovered = Placement::recoverVisibility(normalGeo,
                                                        surface->titlebarGeometry(),
                                                        outputRects);
    if (recovered.topLeft() != normalGeo.topLeft())
        surface->moveNormalGeometryInOutput(recovered.topLeft());
}

OutputListModel *RootSurfaceContainer::outputModel() const
{
    return m_outputModel;
}

void RootSurfaceContainer::moveSurfacesToOutput(const QList<SurfaceWrapper *> &surfaces,
                                                Output *targetOutput,
                                                Output *sourceOutput)
{
    if (!surfaces.isEmpty() && targetOutput) {
        const QRectF targetGeometry = targetOutput->geometry();

        for (auto *surface : surfaces) {
            if (!surface)
                continue;

            // Per surface: the arrange that follows the ownership change asks the
            // same question, so the area recorded by moveToArea() below and the one
            // that arrange compares against cannot differ (and migrate twice).
            const QRectF targetValidGeometry = targetOutput->validGeometryForSurface(surface);

            QSizeF size = surface->size();
            QPointF newPos;

            if (surface->ownsOutput() == targetOutput) {
                newPos = surface->position();
            } else {
                Output *source = sourceOutput ? sourceOutput : surface->ownsOutput();
                if (!source)
                    continue;
                const QRectF sourceGeometry = source->geometry();
                const QPointF relativePos = surface->position() - sourceGeometry.center();
                newPos = targetGeometry.center() + relativePos;
                // The positioning below only handles the visible geometry. While
                // a window is maximized/fullscreen/tiled its normalGeometry() is
                // hidden state that no later pass recovers, so unmaximizing
                // after a hotplug used to land it at the removed output's
                // coordinates. Migrate the restore rect from the old work area
                // to the new one (kwin's Window::moveToArea), which also shrinks
                // a window that no longer fits.
                //
                // This runs before setOwnsOutput(): moveToArea() records the new
                // area along with the rect, so the arrange that follows the
                // ownership change finds nothing left to migrate, and the size it
                // returns is the one the client is going to have once it follows
                // the configure. That size is what the clamp below needs --
                // resize() only asks for it, so surface->size() still reports the
                // old, oversized one and would pin the window to a corner.
                const auto migrated = surface->moveToArea(targetValidGeometry);
                // A Normal window's restore rect is its live geometry and
                // moveToArea() already placed it at the rect it returns, so that
                // rect is where the window has to stay. Taking the center-relative
                // delta above as well would position it a second time and throw the
                // migration away, leaving only its size behind.
                if (migrated && surface->isNormal()) {
                    size = migrated->size();
                    newPos = migrated->topLeft();
                }

                surface->setOwnsOutput(targetOutput);
            }
            // Pull the whole rect back into the target output's work area.
            // recoverVisibility() would only keep a 20px point and the titlebar on
            // screen, leaving the right/bottom edges off it (and allowing a panel to
            // cover it). The center-relative position above is what a window that
            // could not be migrated keeps; for a migrated Normal window this is a
            // no-op, so it costs no second configure.
            surface->setPosition(Placement::boundedTopLeft(newPos, size, targetValidGeometry));
        }
    }
}

void RootSurfaceContainer::setupSeatManagement()
{
    auto *server = WaylandServer::instance();
    if (!server || !server->seatManager()) {
        qCWarning(lcTlCore) << "WaylandServer or seatManager not available for seat management setup";
        return;
    }

    auto *seatManager = server->seatManager();
    const auto &seats = seatManager->seats();

    if (seats.isEmpty()) {
        qCWarning(lcTlCore) << "No seats available for seat management setup";
        return;
    }

    for (auto *seat : std::as_const(seats)) {
        onSeatAdded(seat);
    }

    // Connect to seat lifecycle signals
    connect(seatManager, &SeatManager::seatAdded, this, &RootSurfaceContainer::onSeatAdded);
    connect(seatManager, &SeatManager::seatRemoved, this, &RootSurfaceContainer::onSeatRemoved);
}

void RootSurfaceContainer::setupSurfaceRequestHandlers(SurfaceWrapper *surface)
{
    connect(
        surface,
        &SurfaceWrapper::moveRequested,
        this,
        [this, surface]() {
            WSeat *requestingSeat = determineSeatForRequest(surface);
            if (!requestingSeat) {
                qCWarning(lcTlCore) << "No seat available for move request";
                return;
            }

            if (!beginMoveResizeForSeat(requestingSeat, surface, Qt::Edges{}, /*overrideCursor=*/false))
                return;
            auto *server = WaylandServer::instance();
            if (server) {
                server->activateSurface(surface);
            }
        },
        Qt::DirectConnection);

    connect(
        surface,
        &SurfaceWrapper::resizeRequested,
        this,
        [this, surface](Qt::Edges edges, bool overrideCursor) {
            WSeat *requestingSeat = determineSeatForRequest(surface);
            if (!requestingSeat) {
                qCWarning(lcTlCore) << "No seat available for resize request";
                return;
            }

            if (!beginMoveResizeForSeat(requestingSeat, surface, edges, overrideCursor))
                return;
            if (auto *sh = surface->shellSurface()) {
                sh->setResizeing(true);
            }
            auto *server = WaylandServer::instance();
            if (server) {
                server->activateSurface(surface);
            }
        },
        Qt::DirectConnection);
}

WSeat *RootSurfaceContainer::determineSeatForRequest(SurfaceWrapper *surface)
{
    auto *server = WaylandServer::instance();
    if (!server || !server->seatManager()) {
        return nullptr;
    }

    if (auto *currentEventSeat = server->currentEventSeat()) {
        return currentEventSeat;
    }

    WSeat *lastInteractingSeat = server->getLastInteractingSeat(surface);
    if (lastInteractingSeat) {
        return lastInteractingSeat;
    }

    const auto &seats = server->seatManager()->seats();
    if (!seats.isEmpty()) {
        return seats.first();
    }

    return nullptr;
}

void RootSurfaceContainer::onSeatAdded(WSeat *seat)
{
    if (m_seatContainers.contains(seat))
        return;

    auto *container = new SeatSurfaceManager(seat, this);
    m_seatContainers[seat] = container;

    connect(container, &SeatSurfaceManager::moveResizeChanged, this, &RootSurfaceContainer::moveResizeFinised);
    connect(container, &SeatSurfaceManager::activatedSurfaceChanged, this, [seat]() {
        auto *server = WaylandServer::instance();
        if (server && server->seat() == seat) {
            Q_EMIT server->activatedSurfaceChanged();
        }
    });
}

void RootSurfaceContainer::onSeatRemoved(WSeat *seat)
{
    auto *container = m_seatContainers.take(seat);
    if (container) {
        qCDebug(lcTlCore) << "Removing SeatContainer for seat:" << seat;
        delete container;
    }
}

SeatSurfaceManager *RootSurfaceContainer::getSeatContainer(WSeat *seat) const
{
    return m_seatContainers.value(seat, nullptr);
}

WSeat *RootSurfaceContainer::getDefaultSeat() const
{
    auto *server = WaylandServer::instance();
    if (!server || !server->seatManager()) {
        qCWarning(lcTlCore) << "WaylandServer or seatManager not available";
        return nullptr;
    }

    auto *seatManager = server->seatManager();

    // Prefer the explicitly designated fallback/primary seat
    if (WSeat *fallback = seatManager->fallbackSeat()) {
        return fallback;
    }

    // Fallback: use first from list (QMap order, not predictable — warn)
    const auto &seats = seatManager->seats();
    if (seats.isEmpty()) {
        qCCritical(lcTlCore) << "No seats available - this should not happen in Wayland!";
        return nullptr;
    }
    qCWarning(lcTlCore) << "fallbackSeat() is null, using first seat from seats() as default";
    return seats.first();
}

SeatSurfaceManager *RootSurfaceContainer::getSeatContainerOrDefault(WSeat *seat) const
{
    if (!seat) {
        seat = getDefaultSeat();
        if (!seat) {
            qCCritical(lcTlCore) << "Cannot get default seat";
            return nullptr;
        }
    }

    auto *container = m_seatContainers.value(seat, nullptr);
    if (!container) {
        qCWarning(lcTlCore) << "No container for seat:" << seat;
    }

    return container;
}

void RootSurfaceContainer::dismissAllPopups()
{
    for (auto *container : std::as_const(m_seatContainers)) {
        container->dismissPopups();
    }
}

void RootSurfaceContainer::givePopupFocus(SurfaceWrapper *popupWrapper)
{
    if (!popupWrapper)
        return;

    // Route to the correct seat based on wlr_xdg_popup->seat.
    auto *popupSurface = qobject_cast<WXdgPopupSurface *>(popupWrapper->shellSurface());
    if (!popupSurface)
        return;

    auto *wlrPopup = popupSurface->handle();
    if (!wlrPopup || !wlrPopup->seat)
        return;

    for (auto it = m_seatContainers.constBegin(); it != m_seatContainers.constEnd(); ++it) {
        if (it.key()->handle() == wlrPopup->seat) {
            it.value()->givePopupFocus(popupWrapper);
            return;
        }
    }
}

bool RootSurfaceContainer::beginMoveResizeForSeat(WSeat *seat, SurfaceWrapper *surface, Qt::Edges edges,
                                                bool overrideCursor)
{
    if (!surface)
        return false;

    auto *container = getSeatContainerOrDefault(seat);
    if (!container)
        return false;

    // Geometry changes can only use one seat's drag state for a given surface.
    for (auto *other : std::as_const(m_seatContainers)) {
        if (other != container && other->moveResizeSurface() == surface)
            return false;
    }

    if (container->moveResizeState().surface &&
        container->moveResizeState().surface != surface) {
        // Keep the interrupted drag's geometry and count it as a committed user edit.
        container->endMoveResize(/*alignLayerPosition=*/false,
                                 SeatSurfaceManager::MoveResizeEnd::Commit);
    }

    const auto state = surface->surfaceState();
    const bool wasTiled = edges == Qt::Edges()
        && (state == SurfaceWrapper::State::Tiling || state == SurfaceWrapper::State::Maximized);
    const QRectF tiledGeo = wasTiled ? surface->geometry() : QRectF();

    container->beginMoveResize(surface, edges, overrideCursor);
    if (container->moveResizeSurface() != surface)
        return false;

    // De-tile: keep tiledGeo as the grab reference so the cursor stays on the
    // same relative grab point when the restored or client-negotiated size
    // lands (immediately here if synchronous, or in filterSurfaceGeometryChanged
    // once the client commits).
    if (wasTiled && !tiledGeo.isEmpty() && container->moveResizeState().hasInitialPosition) {
        auto &mrState = container->moveResizeState();
        mrState.startGeometry = tiledGeo;
        const QPointF aligned = surface->alignToPixelGrid(
            container->anchoredPosition(mrState.initialPosition, surface->size()));
        surface->setPosition(aligned);
    }

    WSeat *actualSeat = seat ? seat : getDefaultSeat();
    const bool hasCursor = actualSeat && actualSeat->cursor();
    const QPointF cursor = hasCursor ? actualSeat->cursor()->position() : QPointF();
    if (hasCursor)
        container->moveResizeState().initialPosition = cursor;

    const QRectF startGeometry = container->moveResizeState().startGeometry;
    QPointF grabLocal(startGeometry.width() / 2,
                      qMin(qreal(20), startGeometry.height() / 2));
    if (hasCursor)
        grabLocal = cursor - startGeometry.topLeft();
    surface->beginInteractiveMoveResize(edges == Qt::Edges(), grabLocal);

    return true;
}

void RootSurfaceContainer::doMoveResizeForSeat(WSeat *seat, const QPointF &delta)
{
    auto *container = getSeatContainerOrDefault(seat);
    if (container) {
        container->doMoveResize(delta);
    }
}

QQuickItem *RootSurfaceContainer::ensureEdgeTilePreview()
{
    if (m_edgeTilePreview)
        return m_edgeTilePreview;

    auto *engine = WaylandServer::instance()->qmlEngine();
    if (!engine)
        return nullptr;

    m_edgeTilePreview = engine->createEdgeTilePreview(this);
    if (m_edgeTilePreview)
        m_edgeTilePreview->setZ(OverlayZOrder);
    return m_edgeTilePreview;
}

void RootSurfaceContainer::updateEdgeTilePreview(SurfaceWrapper::TileMode mode, Output *out, WSeat *seat)
{
    if (mode == SurfaceWrapper::TileMode::None || !out) {
        if (m_edgeTilePreview)
            m_edgeTilePreview->setVisible(false);
        return;
    }

    auto *preview = ensureEdgeTilePreview();
    if (!preview)
        return;

    const QRectF geo = out->tileGeometry(mode);
    if (!geo.isValid()) {
        preview->setVisible(false);
        return;
    }

    // Use the dragged surface's current geometry as the animation starting
    // point, so the preview grows from the window (mirrors KWin's outline).
    QRectF sourceGeo;
    if (auto *container = getSeatContainerOrDefault(seat)) {
        if (SurfaceWrapper *surface = container->moveResizeSurface())
            sourceGeo = surface->geometry();
    }

    preview->setProperty("sourceGeometry", QVariant::fromValue(sourceGeo));
    preview->setProperty("targetGeometry", QVariant::fromValue(geo));
    preview->setVisible(true);
}

void RootSurfaceContainer::detectEdgeTilingForSeat(WSeat *seat)
{
    auto *container = getSeatContainerOrDefault(seat);
    if (!container)
        return;

    auto *cfg = WaylandServer::instance()->config();
    const qreal sideTrigger = cfg ? qreal(cfg->edgeSideTriggerDistance()) : 20.0;
    const qreal topTrigger = cfg ? qreal(cfg->edgeTopTriggerDistance()) : 5.0;
    const qreal quadRatio = cfg ? qBound<qreal>(0.0, qreal(cfg->edgeQuadrantZoneRatio()), 0.5) : 0.25;
    auto &mrState = container->moveResizeState();
    SurfaceWrapper::TileMode mode = SurfaceWrapper::TileMode::None;
    Output *out = nullptr;
    bool innerBorder = false;

    if (mrState.surface && mrState.edges == Qt::Edges()) {
        WSeat *actualSeat = seat ? seat : getDefaultSeat();
        WCursor *cursor = actualSeat ? actualSeat->cursor() : nullptr;
        const QPointF pos = cursor ? cursor->position() : QPointF();
        out = outputAt(pos);
        if (out) {
            const QRectF area = out->validGeometry();
            const qreal quadTop = area.top() + area.height() * quadRatio;
            const qreal quadBottom = area.bottom() - area.height() * quadRatio;
            if (pos.x() <= area.left() + sideTrigger) {
                // Left edge: the top/bottom quadrant zones tile to the corner.
                if (pos.y() <= quadTop)
                    mode = SurfaceWrapper::TileMode::TopLeft;
                else if (pos.y() >= quadBottom)
                    mode = SurfaceWrapper::TileMode::BottomLeft;
                else
                    mode = SurfaceWrapper::TileMode::Left;
            } else if (pos.x() >= area.right() - sideTrigger) {
                // Right edge: the top/bottom quadrant zones tile to the corner.
                if (pos.y() <= quadTop)
                    mode = SurfaceWrapper::TileMode::TopRight;
                else if (pos.y() >= quadBottom)
                    mode = SurfaceWrapper::TileMode::BottomRight;
                else
                    mode = SurfaceWrapper::TileMode::Right;
            } else if (pos.y() <= area.top() + topTrigger) {
                // Top edge: maximize only; quadrant zones are exclusive to
                // the left/right edges.
                mode = SurfaceWrapper::TileMode::Maximize;
            }

            if (mode != SurfaceWrapper::TileMode::None
                && !mrState.surface->supportsTileMode(mode)) {
                mode = SurfaceWrapper::TileMode::None;
            }

            // Multi-screen inner-edge detection:
            // Sample 1px outside the edge; if another output covers that
            // point, this is an inner edge
            if (mode != SurfaceWrapper::TileMode::None) {
                QPointF samplePt;
                switch (mode) {
                case SurfaceWrapper::TileMode::Maximize:
                    samplePt = QPointF(pos.x(), area.top() - 1.0);
                    break;
                case SurfaceWrapper::TileMode::Left:
                case SurfaceWrapper::TileMode::TopLeft:
                case SurfaceWrapper::TileMode::BottomLeft:
                    samplePt = QPointF(area.left() - 1.0, pos.y());
                    break;
                case SurfaceWrapper::TileMode::Right:
                case SurfaceWrapper::TileMode::TopRight:
                case SurfaceWrapper::TileMode::BottomRight:
                    samplePt = QPointF(area.right(), pos.y());
                    break;
                case SurfaceWrapper::TileMode::None:
                    break;
                }
                for (Output *o : outputs()) {
                    if (o == out || !isActiveLayoutOutput(o))
                        continue;
                    if (o->geometry().contains(samplePt)) {
                        innerBorder = true;
                        break;
                    }
                }
            }
        }
    }

    // Re-evaluate when the edge state changes, or when the cursor crosses to
    // a different output while the preview is active
    if (mrState.detectedTileMode != mode || mrState.edgeTileInnerBorder != innerBorder
        || out != mrState.detectedTileOutput) {
        mrState.detectedTileMode = mode;
        mrState.edgeTileInnerBorder = innerBorder;
        mrState.detectedTileOutput = out;

        if (mode == SurfaceWrapper::TileMode::None) {
            container->stopEdgeTileDelay();
            mrState.edgeTilePreviewActive = false;
            updateEdgeTilePreview(SurfaceWrapper::TileMode::None, nullptr);
        } else if (innerBorder) {
            container->stopEdgeTileDelay();
            mrState.edgeTilePreviewActive = false;
            updateEdgeTilePreview(SurfaceWrapper::TileMode::None, nullptr);
            container->startEdgeTileDelay();
        } else {
            container->stopEdgeTileDelay();
            mrState.edgeTilePreviewActive = true;
            updateEdgeTilePreview(mode, out, seat);
        }
    }
}

SeatSurfaceManager *RootSurfaceContainer::avoidanceContainer() const
{
    if (m_seatContainers.isEmpty())
        return nullptr;
    return getSeatContainerOrDefault(nullptr);
}

QList<SurfaceWrapper *> RootSurfaceContainer::surfacesAbove(SurfaceWrapper *surface) const
{
    QList<SurfaceWrapper *> result;
    if (!surface || !surface->parentItem())
        return result;
    QQuickItem *parent = surface->parentItem();
    const auto children = parent->childItems();
    const int index = children.indexOf(surface);
    if (index < 0)
        return result;
    for (int i = index + 1; i < children.size(); ++i) {
        auto *wrapper = qobject_cast<SurfaceWrapper *>(children.at(i));
        if (wrapper && wrapper->parentItem() == parent)
            result.append(wrapper);
    }
    return result;
}

void RootSurfaceContainer::clearCollisionEntries(bool restore, SeatSurfaceManager *container)
{
    if (!container)
        container = const_cast<RootSurfaceContainer *>(this)->avoidanceContainer();
    if (restore && container) {
        for (const auto &entry : std::as_const(m_collisionEntries)) {
            if (entry.surface)
                container->animateAvoidedWindow(entry.surface, entry.originalGeometry.topLeft());
        }
    }
    m_collisionEntries.clear();
}

void RootSurfaceContainer::applyRaisedWindowEffects(SurfaceWrapper *active,
                                                    const QList<SurfaceWrapper *> &coveringAbove)
{
    if (!active || !isNormalAvoidanceWindow(active))
        return;
    auto *container = avoidanceContainer();
    if (!container)
        return;

    auto *server = WaylandServer::instance();
    auto *workspace = server ? server->workspace() : nullptr;
    const int currentWorkspace = workspace
        ? (workspace->current() ? workspace->current()->id() : workspace->currentIndex())
        : -1;
    Output *activeOutput = outputAt(active->geometry().center());
    if (!activeOutput)
        activeOutput = active->ownsOutput();

    QList<SurfaceWrapper *> covering;
    for (SurfaceWrapper *other : coveringAbove) {
        if (!isWindowAvoidanceCandidate(other, active, activeOutput, currentWorkspace))
            continue;
        if (!windowRectsOverlap(active->geometry(), other->geometry()))
            continue;
        if (!covering.contains(other))
            covering.append(other);
    }
    if (covering.isEmpty())
        return;

    // Ignore duplicate activation/raise notifications for the same surface
    // and covering set in quick succession (for example a click activating a
    // window followed immediately by its startSystemMove activation request).
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_lastRaiseEffectSurface == active && m_lastRaiseEffectTime > 0
        && now - m_lastRaiseEffectTime < 1000) {
        bool sameCovering = m_lastRaiseEffectCovering.size() == covering.size();
        for (int i = 0; sameCovering && i < covering.size(); ++i)
            sameCovering = m_lastRaiseEffectCovering.at(i) == covering.at(i);
        if (sameCovering)
            return;
    }
    m_lastRaiseEffectSurface = active;
    m_lastRaiseEffectCovering.clear();
    for (SurfaceWrapper *other : covering)
        m_lastRaiseEffectCovering.append(other);
    m_lastRaiseEffectTime = now;
    if (container->hasActiveSlideAnimation())
        container->finishSlideAnimations();

    QList<QRectF> staticObstacles;
    for (SurfaceWrapper *other : surfaces()) {
        if (other == active || covering.contains(other))
            continue;
        if (!isWindowAvoidanceCandidate(other, active, activeOutput, currentWorkspace))
            continue;
        staticObstacles.append(other->geometry());
    }

    QRectF area = activeOutput ? activeOutput->validGeometry() : avoidanceWorkArea(active);
    if (!area.isValid() || area.isEmpty())
        area = avoidanceWorkArea(active);

    if (windowSlideFrontEnabled()) {
        QList<QRectF> coverRects;
        for (SurfaceWrapper *other : covering)
            coverRects.append(other->geometry());
        QRectF target = active->geometry();
        if (area.isValid() && !area.isEmpty()) {
            const AvoidancePlan plan = planAvoidanceTargets(
                area, coverRects, staticObstacles, { active->geometry() }, 20.0);
            if (plan.valid && !plan.targets.isEmpty())
                target = plan.targets.constFirst();
        }
        // Slide front (back -> front): start visually behind the covering
        // window(s), slide out from under them, then move above them at the
        // midpoint and slide back over them to the original place.
        active->stackBefore(covering.constFirst());
        container->animateSlideWindow(active, target.topLeft(), active->position(),
                                      active);
        return;
    }

    // Slide back (front -> back) slides covering windows out above the raised
    // window, then puts the raised window back on top at the midpoint so the
    // covering windows slide back behind it.  Stacked-window avoidance uses
    // the same displacement but keeps the windows where they are.
    const bool slideBack = windowSlideBackEnabled();
    if (slideBack) {
        for (SurfaceWrapper *other : covering)
            other->stackToLast();
    }
    QList<QRectF> moverRects;
    for (SurfaceWrapper *other : covering)
        moverRects.append(other->geometry());
    AvoidancePlan plan;
    if (area.isValid() && !area.isEmpty()) {
        plan = planAvoidanceTargets(area, { active->geometry() }, staticObstacles,
                                    moverRects, 20.0);
    }
    for (int i = 0; i < covering.size(); ++i) {
        SurfaceWrapper *other = covering.at(i);
        const QRectF original = other->geometry();
        const QRectF target = (plan.valid && i < plan.targets.size())
            ? plan.targets.at(i)
            : original;
        if (slideBack) {
            container->animateSlideWindow(other,
                                          target.topLeft(),
                                          other->position(), active);
        } else {
            container->animateAvoidedWindow(other, target.topLeft());
        }
    }
}

QRectF RootSurfaceContainer::updateWindowAvoidance(SurfaceWrapper *active,
                                                   const QRectF &proposedGeometry,
                                                   bool clampActive,
                                                   SeatSurfaceManager *container)
{
    if (!active || !container)
        return proposedGeometry;

    if (!isNormalAvoidanceWindow(active)) {
        clearCollisionEntries(true, container);
        return proposedGeometry;
    }

    QRectF proposed = proposedGeometry;
    auto *server = WaylandServer::instance();
    auto *workspace = server ? server->workspace() : nullptr;
    const int currentWorkspace = workspace
        ? (workspace->current() ? workspace->current()->id() : workspace->currentIndex())
        : -1;
    Output *activeOutput = outputAt(proposed.center());
    if (!activeOutput)
        activeOutput = active->ownsOutput();
    const QRectF area = activeOutput ? activeOutput->validGeometry()
                                     : avoidanceWorkArea(active);

    auto &entries = m_collisionEntries;
    entries.removeIf([](const AvoidanceEntry &entry) { return !entry.surface; });

    auto findEntry = [&entries](SurfaceWrapper *surface) {
        for (int i = 0; i < entries.size(); ++i) {
            if (entries.at(i).surface == surface)
                return i;
        }
        return -1;
    };

    // Windows whose original area no longer intersects the active window
    // return to where they were before the active window pushed them away.
    for (auto it = entries.begin(); it != entries.end();) {
        SurfaceWrapper *other = it->surface;
        if (!isWindowAvoidanceCandidate(other, active, activeOutput, currentWorkspace)
            || !windowRectsOverlap(proposed, it->originalGeometry)) {
            if (other)
                container->animateAvoidedWindow(other, it->originalGeometry.topLeft());
            it = entries.erase(it);
        } else {
            ++it;
        }
    }

    // Avoid all overlapping normal/tiled windows, including windows that
    // already overlapped when the window was activated or the drag started.
    const auto allSurfaces = surfaces();
    for (SurfaceWrapper *other : allSurfaces) {
        if (!isWindowAvoidanceCandidate(other, active, activeOutput, currentWorkspace))
            continue;
        if (findEntry(other) >= 0)
            continue;
        const QRectF original = other->geometry();
        if (!windowRectsOverlap(proposed, original))
            continue;
        AvoidanceEntry entry;
        entry.surface = other;
        entry.originalGeometry = original;
        entry.targetGeometry = original;
        entries.append(entry);
    }

    if (entries.isEmpty())
        return proposed;

    auto planCurrent = [&]() -> AvoidancePlan {
        QRectF planArea = area;
        if (!planArea.isValid() || planArea.isEmpty()) {
            planArea = proposed;
            for (const auto &entry : std::as_const(entries))
                planArea = planArea.united(entry.originalGeometry);
            for (SurfaceWrapper *other : allSurfaces) {
                if (!other || other == active || findEntry(other) >= 0)
                    continue;
                if (!isWindowAvoidanceCandidate(other, active, activeOutput, currentWorkspace))
                    continue;
                planArea = planArea.united(other->geometry());
            }
            planArea = planArea.adjusted(-1, -1, 1, 1);
        }
        QList<QRectF> movers;
        movers.reserve(entries.size());
        for (const auto &entry : std::as_const(entries))
            movers.append(entry.originalGeometry);
        QList<QRectF> obstacles;
        for (SurfaceWrapper *other : allSurfaces) {
            if (!other || other == active || findEntry(other) >= 0)
                continue;
            if (!isWindowAvoidanceCandidate(other, active, activeOutput, currentWorkspace))
                continue;
            obstacles.append(other->geometry());
        }
        return planAvoidanceTargets(planArea, { proposed }, obstacles, movers, 0.0);
    };

    AvoidancePlan lastPlan;
    for (int pass = 0; pass < 4; ++pass) {
        for (auto it = entries.begin(); it != entries.end();) {
            SurfaceWrapper *other = it->surface;
            if (!other
                || !isWindowAvoidanceCandidate(other, active, activeOutput, currentWorkspace)
                || !windowRectsOverlap(proposed, it->originalGeometry)) {
                if (other)
                    container->animateAvoidedWindow(other, it->originalGeometry.topLeft());
                it = entries.erase(it);
            } else {
                ++it;
            }
        }
        if (entries.isEmpty())
            return proposed;

        const AvoidancePlan plan = planCurrent();
        lastPlan = plan;
        if (!plan.valid || plan.targets.size() != entries.size())
            break;

        if (clampActive) {
            bool adjusted = false;
            for (int i = 0; i < entries.size(); ++i) {
                const QRectF &target = plan.targets.at(i);
                if (!windowRectsOverlap(proposed, target))
                    continue;
                const qreal leftShift = proposed.right() - target.left();
                const qreal rightShift = target.right() - proposed.left();
                const qreal upShift = proposed.bottom() - target.top();
                const qreal downShift = target.bottom() - proposed.top();
                QRectF adjustedRect = proposed;
                if (leftShift <= rightShift && leftShift <= upShift && leftShift <= downShift)
                    adjustedRect.moveLeft(proposed.left() - leftShift);
                else if (rightShift <= upShift && rightShift <= downShift)
                    adjustedRect.moveLeft(proposed.left() + rightShift);
                else if (upShift <= downShift)
                    adjustedRect.moveTop(proposed.top() - upShift);
                else
                    adjustedRect.moveTop(proposed.top() + downShift);
                adjustedRect.moveTopLeft(active->alignToPixelGrid(adjustedRect.topLeft()));
                if (adjustedRect.topLeft() != proposed.topLeft()) {
                    proposed = adjustedRect;
                    adjusted = true;
                    break;
                }
            }
            if (adjusted)
                continue;
        }

        for (int i = 0; i < entries.size(); ++i) {
            SurfaceWrapper *other = entries.at(i).surface;
            if (!other)
                continue;
            const QRectF target = plan.targets.at(i);
            entries[i].targetGeometry = target;
            container->animateAvoidedWindow(other, target.topLeft());
        }
        return proposed;
    }

    if (lastPlan.valid && lastPlan.targets.size() == entries.size()) {
        for (int i = 0; i < entries.size(); ++i) {
            SurfaceWrapper *other = entries.at(i).surface;
            if (!other)
                continue;
            const QRectF target = lastPlan.targets.at(i);
            entries[i].targetGeometry = target;
            container->animateAvoidedWindow(other, target.topLeft());
        }
    }
    return proposed;
}

bool RootSurfaceContainer::isSlideEffectRunning() const
{
    auto *container = const_cast<RootSurfaceContainer *>(this)->avoidanceContainer();
    return container && container->hasActiveSlideAnimation();
}

void RootSurfaceContainer::onActiveSurfaceChanged(SurfaceWrapper *surface,
                                                  const QList<SurfaceWrapper *> &coveringAbove)
{
    if (!surface || !isNormalAvoidanceWindow(surface))
        return;
    if (windowSlideEffectEnabled() || windowStackedAvoidanceEnabled())
        applyRaisedWindowEffects(surface, coveringAbove);
}

void RootSurfaceContainer::refreshWindowAvoidance()
{
    // Avoidance is applied once when a window is raised / collides; only the
    // collision-push tracking needs to be dropped if the feature is disabled.
    if (windowCollisionPushEnabled())
        return;
    if (!m_collisionEntries.isEmpty() || m_collisionActive) {
        clearCollisionEntries(false, avoidanceContainer());
        m_collisionActive = nullptr;
    }
}

QRectF RootSurfaceContainer::avoidOtherWindows(SeatSurfaceManager *container,
                                               const QRectF &proposedGeometry)
{
    if (!container)
        return proposedGeometry;
    SurfaceWrapper *active = container->moveResizeState().surface;
    if (!active)
        return proposedGeometry;
    if (!windowCollisionPushEnabled()) {
        if (!m_collisionEntries.isEmpty() || m_collisionActive) {
            clearCollisionEntries(false, container);
            m_collisionActive = nullptr;
        }
        return proposedGeometry;
    }
    if (m_collisionActive != active) {
        clearCollisionEntries(true, container);
        m_collisionActive = active;
    }
    return updateWindowAvoidance(active, proposedGeometry,
                                 container->moveResizeState().edges == Qt::Edges(), container);
}

void RootSurfaceContainer::finishWindowAvoidance(SeatSurfaceManager *container, bool restore)
{
    clearCollisionEntries(restore, container);
    m_collisionActive = nullptr;
}

void RootSurfaceContainer::endMoveResizeForSeat(WSeat *seat)
{
    auto *container = getSeatContainerOrDefault(seat);
    if (container) {
        container->endMoveResize(/*alignLayerPosition=*/true,
                                 SeatSurfaceManager::MoveResizeEnd::Commit,
                                 /*applyDetectedTile=*/true);
    }
    updateEdgeTilePreview(SurfaceWrapper::TileMode::None, nullptr);
}

void RootSurfaceContainer::cancelMoveResizeForSeat(WSeat *seat)
{
    auto *container = getSeatContainerOrDefault(seat);
    if (container) {
        container->cancelMoveResize();
    }
    updateEdgeTilePreview(SurfaceWrapper::TileMode::None, nullptr);
}

SurfaceWrapper *RootSurfaceContainer::getMoveResizeSurfaceForSeat(WSeat *seat) const
{
    auto *container = getSeatContainerOrDefault(seat);
    return container ? container->moveResizeSurface() : nullptr;
}

bool RootSurfaceContainer::isInMoveResizeForSeat(WSeat *seat) const
{
    auto *container = getSeatContainer(seat);
    return container && container->moveResizeState().surface;
}

void RootSurfaceContainer::setActivatedSurfaceForSeat(WSeat *seat, SurfaceWrapper *surface,
                                                      Qt::FocusReason reason)
{
    auto *container = getSeatContainer(seat);
    if (container) {
        container->setActivatedSurface(surface, reason);
    }
}

SurfaceWrapper *RootSurfaceContainer::getActivatedSurfaceForSeat(WSeat *seat) const
{
    auto *container = getSeatContainer(seat);
    if (container) {
        return container->activatedSurface();
    }
    return nullptr;
}
