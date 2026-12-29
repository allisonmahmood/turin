import QtQuick
import QtQuick.Effects

// One styled frame: the backdrop, the padded window with its corners, shadow and
// transparency, the zoom, and the camera. The editor's preview, the card and the offscreen
// exporter all draw it, so what you see is what exports.
Item {
    id: scene

    property var edit: ({
    })
    property string screenSource: ""
    property string cameraSource: ""
    property real sourceAspect: 16 / 9
    property real zoom: 1
    property real focusX: 0.5
    property real focusY: 0.5
    property var crop: edit.crop || [0, 0, 1, 1]
    // Whether the crop still holds a corner of the recording.
    property bool cornered: (crop[0] < 0.001 || crop[0] + crop[2] > 0.999) && (crop[1] < 0.001 || crop[1] + crop[3] > 0.999)
    property real pad: (edit.padding ?? 0.07) * width
    property real ratio: sourceAspect * crop[2] / crop[3]
    property real frameW: Math.min(width - 2 * pad, (height - 2 * pad) * ratio)
    property real frameH: frameW / ratio
    property real frameX: (width - frameW) / 2
    property real frameY: (height - frameH) / 2
    property real windowOpacity: edit.windowTransparency === "light" ? 0.96 : edit.windowTransparency === "custom" ? (edit.windowOpacity ?? 0.96) : 1
    property real cameraW: (edit.cameraSize ?? 0.18) * width
    property real cameraH: cameraW * (edit.cameraShape === "circle" ? 1 : 0.75)
    property real cameraX: Math.min(width - cameraW, Math.max(0, (edit.cameraX ?? 0.79) * width))
    property real cameraY: Math.min(height - cameraH, Math.max(0, (edit.cameraY ?? 0.75) * height))
    property real cameraRadius: edit.cameraShape === "circle" ? cameraW / 2 : Math.min(cameraW, cameraH) * (edit.cameraCorners ?? 0.12)

    width: 1920
    height: 1080

    Rectangle {
        anchors.fill: parent
        color: scene.edit.color || "#182638"
    }

    Image {
        anchors.fill: parent
        source: scene.edit.background ? "file:" + scene.edit.background : ""
        fillMode: Image.PreserveAspectCrop
        // Decode at least 1080p, and no more than the largest (4K) export needs.
        sourceSize: Qt.size(Math.min(3840, Math.max(1920, scene.width)), Math.min(2160, Math.max(1080, scene.height)))
        asynchronous: false
    }

    // A padded, inverse mask keeps the shadow outside the window. No opaque
    // backing may sit behind the recording when its opacity is reduced.
    Item {
        id: shadowCaster
        property real margin: 32 + scene.width * 0.01
        x: scene.frameX - margin
        y: scene.frameY - margin
        width: scene.frameW + 2 * margin
        height: scene.frameH + 2 * margin
        visible: false
        layer.enabled: true

        Rectangle {
            id: shape
            x: shadowCaster.margin
            y: shadowCaster.margin
            width: scene.frameW
            height: scene.frameH
            // A recorded window has nothing outside its own round corners to show.
            radius: Math.max((scene.edit.corners ?? 0.015) * scene.width, scene.cornered ? (scene.edit.sourceCorner ?? 0) * scene.frameW / scene.crop[2] : 0)
            color: "white"
        }
    }

    MultiEffect {
        source: shadowCaster
        anchors.fill: shadowCaster
        autoPaddingEnabled: false
        maskEnabled: true
        maskSource: shadowCaster
        maskInverted: true
        shadowEnabled: true
        shadowBlur: 0.6
        shadowOpacity: scene.edit.shadow ?? 0.45
        shadowVerticalOffset: scene.width * 0.01
    }

    Item {
        id: viewport

        x: scene.frameX
        y: scene.frameY
        width: scene.frameW
        height: scene.frameH
        clip: true
        visible: false

        Image {
            source: scene.screenSource
            cache: false
            width: viewport.width / scene.crop[2] * scene.zoom
            height: viewport.height / scene.crop[3] * scene.zoom
            x: -scene.crop[0] * width - Math.min(viewport.width * (scene.zoom - 1), Math.max(0, ((scene.focusX - scene.crop[0]) / scene.crop[2]) * viewport.width * scene.zoom - viewport.width / 2))
            y: -scene.crop[1] * height - Math.min(viewport.height * (scene.zoom - 1), Math.max(0, ((scene.focusY - scene.crop[1]) / scene.crop[3]) * viewport.height * scene.zoom - viewport.height / 2))
        }

    }

    Rectangle {
        id: mask

        width: viewport.width
        height: viewport.height
        radius: shape.radius
        color: "white"
        visible: false
        layer.enabled: true
    }

    MultiEffect {
        source: viewport
        anchors.fill: viewport
        opacity: scene.windowOpacity
        maskEnabled: true
        maskSource: mask
        autoPaddingEnabled: false
    }

    Image {
        id: cam

        source: scene.cameraSource
        cache: false
        visible: false
        fillMode: Image.PreserveAspectCrop
        width: scene.cameraW
        height: scene.cameraH
        x: scene.cameraX
        y: scene.cameraY
    }

    Rectangle {
        id: cmask

        width: cam.width
        height: cam.height
        radius: scene.cameraRadius
        color: "white"
        visible: false
        layer.enabled: true
    }

    Rectangle {
        id: cameraShadowShape

        x: cam.x
        y: cam.y
        width: cam.width
        height: cam.height
        radius: scene.cameraRadius
        color: "white"
        visible: false
    }

    MultiEffect {
        source: cameraShadowShape
        anchors.fill: cameraShadowShape
        visible: (scene.edit.camera ?? true) && scene.cameraSource !== ""
        shadowEnabled: true
        shadowBlur: 0.5
        shadowOpacity: scene.edit.cameraShadow ?? 0.45
        shadowVerticalOffset: scene.width * 0.004
    }

    MultiEffect {
        source: cam
        anchors.fill: cam
        maskEnabled: true
        maskSource: cmask
        visible: (scene.edit.camera ?? true) && scene.cameraSource !== ""
        autoPaddingEnabled: false
    }

}
