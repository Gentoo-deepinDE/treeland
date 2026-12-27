// Copyright (C) 2023-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

import QtQuick
import Treeland
import Waylib.Server
import QtQuick.Effects

Item {
    id: root

    enum Direction {
        Show = 1,
        Hide
    }

    signal finished

    required property SurfaceWrapper target
    required property var direction
    property bool shatter: false
    readonly property bool useShatter: shatter && direction === NewAnimation.Direction.Hide
    property int duration: (useShatter ? 750 : 400) * WaylandServer.animationSpeed
    property var enableBlur: false

    x: target.x
    y: target.y
    width: target.width
    height: target.height
    transform: [
        Rotation {
            id: rotation
            origin.x: width / 2
            origin.y: height / 2
            axis {
                x: 1
                y: 0
                z: 0
            }
            angle: 0
        }
    ]

    function start() {
        animation.start();
    }

    Loader {
        // A shattering window hides its source and draws only shards; keep the
        // blurred backdrop disabled so no full-size blur rectangle lingers.
        active: root.enableBlur && !root.useShatter
        anchors.fill: parent
        sourceComponent: Blur {
            anchors.fill: parent
            effectConfig: root.target.desktop?.config ?? WaylandServer.config
            radius: root.target.presentationFrameGeometry.radius
        }
    }

    ShaderEffectSource {
        id: effect
        // 50 > shadow width
        x: -50
        y: -50
        width: root.target.width + 100
        height: root.target.height + 100
        anchors.centerIn: parent
        live: direction === NewAnimation.Direction.Show
        hideSource: true
        sourceItem: root.target
        sourceRect: Qt.rect(effect.x, effect.y, effect.width, effect.height)
        visible: !root.useShatter
    }

    ShaderEffectSource {
        id: shatterSource
        anchors.fill: parent
        live: false
        hideSource: true
        sourceItem: root.target
        sourceRect: Qt.rect(0, 0, width, height)
        visible: false
    }

    ShatterLayerEffect {
        id: shatterEffect
        anchors.fill: parent
        visible: root.useShatter
        source: shatterSource
        progress: 0
        opacity: 1
    }

    ParallelAnimation {
        id: animation

        onFinished: {
            // Defer the signal emission to avoid deleting animation objects in the same callback stack.
            Qt.callLater(function() {
                root.finished();
            })
        }

        PropertyAnimation {
            target: rotation
            property: "angle"
            duration: root.duration
            from: root.direction === NewAnimation.Direction.Show ? 75 : 0
            to: root.direction === NewAnimation.Direction.Show ? 0 : (root.useShatter ? 0 : 75)
            easing.type: Easing.OutExpo
        }
        PropertyAnimation {
            target: root
            property: "scale"
            duration: root.duration
            from: root.direction === NewAnimation.Direction.Show ? 0.3 : 1
            to: root.direction === NewAnimation.Direction.Show ? 1 : (root.useShatter ? 1 : 0.3)
            easing.type: Easing.OutExpo
        }
        PropertyAnimation {
            target: root
            property: "opacity"
            duration: root.duration
            from: root.direction === NewAnimation.Direction.Show ? 0 : 1
            to: root.direction === NewAnimation.Direction.Show ? 1 : (root.useShatter ? 1 : 0)
            easing.type: root.direction === NewAnimation.Direction.Show ? Easing.Linear : Easing.OutExpo
        }
        NumberAnimation {
            target: shatterEffect
            property: "progress"
            duration: root.duration
            from: 0
            to: 1
            easing.type: Easing.Linear
        }
        NumberAnimation {
            target: shatterEffect
            property: "opacity"
            duration: root.duration
            from: 1
            to: 0
            easing.type: Easing.Linear
        }
    }
}
