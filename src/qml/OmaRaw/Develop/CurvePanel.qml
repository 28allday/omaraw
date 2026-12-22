pragma ComponentBehavior: Bound
import QtQuick
import OmaRaw.Ui

// One graph for five curves. Luma works over the finished picture. RGB, R, G
// and B are the engine's rgb curve module: either one RGB curve or three
// separate ones, before the tone mapper. Looking at a curve changes nothing; drawing on it does.
Column {
    id: root
    property bool saveEnabled: true
    signal savePresetRequested(string operation, string label)
    readonly property var curve: engine.curve || ({})
    readonly property bool found: curve.found === true
    readonly property bool linked: curve.linked !== false
    readonly property bool moduleOn: curve.enabled === true
    readonly property var channels: curve.channels || []
    readonly property var lineColors: [Theme.accent, "#F04545", "#21C45E", "#3B82F6"]
    spacing: Theme.s1

    readonly property var luma: curve.luma || ({})
    readonly property var straight: ({xs: [0, 1], ys: [0, 1], type: channels.length > 0 ? channels[0].type : 2})
    // What the graph shows for Luma, RGB, R, G and B. While there is one RGB
    // curve, the colours start from it; while they are separate, RGB is a new line.
    readonly property var curves: [luma, linked ? channels[0] || ({}) : straight].concat([0, 1, 2].map(c => channels[linked ? 0 : c] || ({})))
    readonly property var names: ["luma", "rgb", "red", "green", "blue"]
    property int index: 0
    readonly property bool lumaShown: index === 0
    readonly property var current: curves[index]
    readonly property bool currentOn: lumaShown ? luma.enabled === true : moduleOn
    readonly property bool currentFound: lumaShown ? luma.found === true : found
    readonly property bool separate: !linked && channels.some(c => bent(c))
    // Interpolation choices in the order shown; engine types 2, 1, 0.
    readonly property var typeOrder: [2, 1, 0]
    function bent(c) { return (c.xs || []).some((x, i) => Math.abs(x - c.ys[i]) > 1e-5) }
    // Whether this curve is in use, for its dot.
    function marked(i) { return (i < 1 || (i === 1) === linked) && bent(curves[i]) }
    readonly property var parametric: engine.parametric || ({})

    // Parametric: four regions over the display-referred tone curve module.
    BlockHeading {
        text: qsTr("Tone regions"); tip: qsTr("Lighten or darken the highlights, lights, darks and shadows with four sliders: a curve without drawing one.")
        operation: root.parametric.found === true ? "tonecurve" : ""; on: root.parametric.enabled === true
        eyeName: "parametricEnabled"; saveEnabled: root.saveEnabled
        onEyeClicked: engine.setModuleEnabled("tonecurve", !root.parametric.enabled)
        onSavePresetRequested: (operation, label) => root.savePresetRequested(operation, label)
        IconButton { iconName: "rotate-ccw"; text: qsTr("Reset the regions"); tip: qsTr("Puts highlights, lights, darks and shadows back to zero."); enabled: root.parametric.found === true; onClicked: engine.resetParametric() }
    }
    Repeater {
        model: [[0, qsTr("Highlights"), "highlights"], [1, qsTr("Lights"), "lights"], [2, qsTr("Darks"), "darks"], [3, qsTr("Shadows"), "shadows"]]
        Item {
            id: region
            required property var modelData
            width: parent.width; height: regionField.implicitHeight + Theme.s1
            EditCoalescer {
                id: rthrottle
                onSend: v => engine.setParametric(region.modelData[0], v)
            }
            SliderField {
                id: regionField
                anchors.left: parent.left; anchors.right: parent.right
                anchors.leftMargin: Theme.s3; anchors.rightMargin: Theme.s3
                anchors.verticalCenter: parent.verticalCenter
                stacked: true; resetOnDoubleClick: true
                label: region.modelData[1]
                tip: qsTr("Lightens or darkens this part of the tonal range; the four regions blend into each other. Double-click resets it.")
                labelWidth: 96
                from: -100; to: 100; origin: 0; decimals: 0
                value: root.parametric[region.modelData[2]] !== undefined ? root.parametric[region.modelData[2]] : 0
                opacity: root.parametric.enabled === true ? 1 : 0.7
                onEdited: v => rthrottle.push(v)
                onEditingFinished: v => rthrottle.flush(v)
                TapHandler { acceptedButtons: Qt.RightButton; onTapped: engine.setParametric(region.modelData[0], 0) }
            }
        }
    }
    Item { width: parent.width; height: Theme.s2 }

    BlockHeading {
        text: root.lumaShown ? qsTr("Luma curve") : qsTr("RGB curves")
        tip: root.lumaShown ? qsTr("Draw the brightness curve yourself: click to add a point and drag it; right-click a point, or drag it off the graph, to remove it. It works on the finished picture.")
                         : qsTr("One RGB curve, or separate red, green and blue ones: click to add a point and drag it; right-click a point, or drag it off the graph, to remove it. They work on the scene's light, before Contrast.")
        readonly property string tool: root.lumaShown ? "omarawcurve" : "rgbcurve"
        operation: root.currentFound ? tool : ""; on: root.currentOn; saveEnabled: root.saveEnabled
        onEyeClicked: engine.setModuleEnabled(tool, !root.currentOn)
        onSavePresetRequested: (operation, label) => root.savePresetRequested(operation, label)
    }
    Item {
        width: parent.width; height: Theme.hControl
        SegmentedControl {
            anchors.left: parent.left; anchors.leftMargin: Theme.s3
            anchors.verticalCenter: parent.verticalCenter
            // A dot marks the curves that are not straight.
            labels: [qsTr("Luma"), "RGB", "R", "G", "B"].map((l, i) => root.marked(i) ? l + " •" : l)
            names: [qsTr("Luma curve"), qsTr("RGB curve"), qsTr("Red curve"), qsTr("Green curve"), qsTr("Blue curve")]
            tips: [qsTr("Changes brightness and keeps each colour's hue and saturation."), qsTr("One curve for all three channels."), qsTr("A curve for red alone."), qsTr("A curve for green alone."), qsTr("A curve for blue alone.")]
            currentIndex: root.index
            enabled: root.found
            onActivated: i => { editor.finishDrag(); if (throttle.has) throttle.flush(throttle.pending); editor.selected = -1; root.index = i }
        }
        IconButton {
            anchors.right: parent.right; anchors.rightMargin: Theme.s3
            anchors.verticalCenter: parent.verticalCenter
            iconName: "rotate-ccw"
            text: qsTr("Reset this curve to a straight line")
            tip: qsTr("Removes every point on the curve shown; the other curves stay.")
            enabled: root.bent(root.current)
            onClicked: { editor.selected = -1; engine.resetPointCurve(root.names[root.index]) }
        }
    }
    CurveEditor {
        id: editor
        objectName: "curveEditor"
        x: Theme.s3
        width: parent.width - Theme.s3 * 2
        height: width
        luma: root.lumaShown
        channel: root.current
        lineColor: [Theme.textPrimary].concat(root.lineColors)[root.index]
        dimmed: !root.currentOn
        enabled: root.currentFound
        onEdited: (xs, ys, final) => {
            const edit = {name: root.names[root.index], xs: xs, ys: ys}
            if (final) throttle.flush(edit); else throttle.push(edit)
        }
    }
    EditCoalescer {
        id: throttle
        onSend: e => engine.setPointCurve(e.name, e.xs, e.ys)
    }
    Item {
        width: parent.width; height: Theme.hControl
        Text {
            anchors.left: parent.left; anchors.leftMargin: Theme.s3
            anchors.verticalCenter: parent.verticalCenter
            readonly property int at: editor.selected
            // Luma's scale is the picture's own 0 to 255; the others are the engine's.
            function level(v) { return root.lumaShown ? Math.round(v * 255) : v.toFixed(3) }
            text: at >= 0 && at < editor.xs.length
                  ? qsTr("Point %1: %2 → %3").arg(at + 1).arg(level(editor.xs[at])).arg(level(editor.ys[at]))
                  : editor.hoverX >= 0 ? qsTr("%1 → %2").arg(level(editor.hoverX)).arg(level(editor.curveAt(editor.hoverX)))
                  : qsTr("%1 points").arg(editor.xs.length)
            font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted
        }
        ComboField {
            objectName: "curveType"
            visible: !root.lumaShown
            anchors.right: parent.right; anchors.rightMargin: Theme.s3
            anchors.verticalCenter: parent.verticalCenter
            width: 128
            model: [qsTr("Monotone"), qsTr("Catmull-Rom"), qsTr("Cubic spline")]
            tipTitle: qsTr("Curve type"); tip: qsTr("How the line runs between points: monotone never overshoots, the splines are smoother.")
            currentIndex: Math.max(0, root.typeOrder.indexOf(root.current.type))
            // On a curve not in use yet there is no line to change.
            enabled: root.found && (root.index === 1) === root.linked
            onActivated: i => engine.setPointCurve(root.names[root.index], root.current.xs, root.current.ys, root.typeOrder[i])
        }
    }
    Text {
        x: Theme.s3; width: parent.width - Theme.s3 * 2
        text: root.index === 1 && root.separate ? qsTr("Red, green and blue have their own curves on this photo. Drawing here replaces them with one.")
            : root.index > 1 && root.linked && root.bent(root.current) ? qsTr("Starts as a copy of the RGB curve. Drawing here gives each colour its own.")
            : qsTr("Click the curve to add a point, drag to shape it, right-click a point to remove it.")
        wrapMode: Text.WordWrap
        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted
    }
}
