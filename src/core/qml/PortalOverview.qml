// Copyright (C) 2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

import QtQuick
import Treeland
import Waylib.Server

Item {
    id: root

    property QtObject portal: null
    property bool expanded: false
    readonly property int animationDuration: 280 * Math.max(0.25, Math.min(4.0, WaylandServer.animationSpeed))

    Component.onCompleted: {
        if (WaylandServer.noAnimation)
            root.expanded = true
        else
            Qt.callLater(function() { root.expanded = true })
    }

    Rectangle {
        anchors.fill: parent
        color: "#f2101118"
        opacity: root.expanded ? 1 : 0
        Behavior on opacity {
            enabled: !WaylandServer.noAnimation
            NumberAnimation {
                duration: root.animationDuration
                easing.type: Easing.OutCubic
            }
        }
    }

    Repeater {
        model: root.portal ? root.portal.windowModel : null

        Item {
            id: tile
            required property var wrapper
            required property rect originalGeometry
            required property rect tileGeometry
            required property string uuid
            required property int index

            readonly property bool hovered: root.portal && root.portal.hoveredIndex === index

            visible: wrapper !== null
            x: root.expanded ? tileGeometry.x : originalGeometry.x
            y: root.expanded ? tileGeometry.y : originalGeometry.y
            width: root.expanded ? tileGeometry.width : originalGeometry.width
            height: root.expanded ? tileGeometry.height : originalGeometry.height
            opacity: root.expanded ? 1 : 0
            scale: hovered ? 1.035 : 1.0
            transformOrigin: Item.Center
            z: hovered ? 1 : 0

            Behavior on x {
                enabled: !WaylandServer.noAnimation && tile.originalGeometry.width > 0
                NumberAnimation { duration: root.animationDuration; easing.type: Easing.OutQuint }
            }
            Behavior on y {
                enabled: !WaylandServer.noAnimation && tile.originalGeometry.height > 0
                NumberAnimation { duration: root.animationDuration; easing.type: Easing.OutQuint }
            }
            Behavior on width {
                enabled: !WaylandServer.noAnimation
                NumberAnimation { duration: root.animationDuration; easing.type: Easing.OutQuint }
            }
            Behavior on height {
                enabled: !WaylandServer.noAnimation
                NumberAnimation { duration: root.animationDuration; easing.type: Easing.OutQuint }
            }
            Behavior on opacity {
                enabled: !WaylandServer.noAnimation
                NumberAnimation { duration: root.animationDuration * 0.7; easing.type: Easing.OutCubic }
            }
            Behavior on scale {
                enabled: !WaylandServer.noAnimation
                NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
            }

            SurfaceProxy {
                anchors.fill: parent
                surface: tile.wrapper
                live: true
                smooth: true
            }

            Rectangle {
                anchors.fill: parent
                radius: 10
                color: "transparent"
                border.width: tile.hovered ? 3 : 1
                border.color: tile.hovered ? "#66b7ff" : "#33ffffff"
            }
        }
    }
}
