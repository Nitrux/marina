// SPDX-License-Identifier: BSD-3-Clause

import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Window

import org.mauikit.controls as Maui

Window
{
    id: root

    readonly property int collapsedHeight: 3
    readonly property int availableWidth: Math.max(1, Screen.width - 24)
    readonly property int launcherHoverInset:
        Math.ceil((dockModel.iconSize + 8) * 0.06) + 1
    readonly property real naturalWidth:
        Math.max(1, dockContent.width + 20 + (launcherHoverInset * 2))
    property bool autoHideExpanded: true
    property int transientSurfaceCount: 0
    readonly property bool dockExpanded: !dockModel.autoHide
                                         || autoHideExpanded
                                         || transientSurfaceCount > 0
    property real presentationWidth:
        Math.min(availableWidth,
                 dockModel.dockWidth > 0
                 ? Math.max(dockModel.dockWidth, naturalWidth)
                 : naturalWidth)
    property bool inputRegionHidden: false
    readonly property int launcherTransitionDuration: 220
    readonly property int expandedHeight: dockModel.dockHeight
                                               + (dockModel.autoHide ? dockModel.edgeMargin : 0)
    property real hiddenOffset: dockExpanded ? 0 : expandedHeight
    property real presentationHeight: expandedHeight
    readonly property int launcherShortcutCount: 10
    property bool launcherShortcutMode: false
    property bool launcherShortcutWasHidden: false


    visible: false
    width: availableWidth
    minimumWidth: availableWidth
    maximumWidth: availableWidth
    height: Math.round(presentationHeight)
    minimumHeight: Math.round(presentationHeight)
    maximumHeight: Math.round(presentationHeight)
    color: "transparent"
    flags: Qt.FramelessWindowHint | Qt.Tool | Qt.WindowDoesNotAcceptFocus
    title: i18n("Marina")

    Component.onCompleted:
    {
        root.contentItem.clip = true
        root.setDockInputRegion(false)
        if (dockModel.autoHide && !dockHover.hovered)
            hideTimer.restart()
    }

    function setDockInputRegion(hidden)
    {
        inputRegionHidden = hidden
        updateInputRegion()
    }

    function updateInputRegion()
    {
        autoHideInputController.setInputRegion(root, inputRegionHidden,
                                              Qt.rect(dockBackground.x, 0,
                                                      dockBackground.width, root.height))
    }

    // Keep launcher changes inside a stable layer surface; only its input area follows the dock.
    onPresentationWidthChanged: Qt.callLater(root.updateInputRegion)

    onWidthChanged:
    {
        if (!dockExpanded && dockModel.autoHide)
            inputRegionHidden = true
        Qt.callLater(root.updateInputRegion)
    }

    onHeightChanged:
    {
        if (!dockExpanded && dockModel.autoHide)
            inputRegionHidden = true
        Qt.callLater(root.updateInputRegion)
    }

    onTransientSurfaceCountChanged:
    {
        if (transientSurfaceCount > 0)
        {
            autoHideExpanded = true
            hideTimer.stop()
        }
        else if (dockModel.autoHide
                 && autoHideExpanded
                 && !dockHover.hovered
                 && !root.launcherShortcutMode)
        {
            hideTimer.restart()
        }
    }

    Behavior on hiddenOffset
    {
        NumberAnimation
        {
            duration: 140
            easing.type: Easing.OutCubic
            onRunningChanged:
            {
                if (!running && !root.dockExpanded)
                {
                    root.setDockInputRegion(true)
                }
            }
        }
    }

    onDockExpandedChanged:
    {
        if (dockExpanded)
        {
            root.setDockInputRegion(false)
        }
    }

    HoverHandler
    {
        id: dockHover

        onHoveredChanged:
        {
            if (!hovered)
                previewPopup.dismiss()

            if (hovered)
            {
                root.autoHideExpanded = true
                root.setDockInputRegion(false)
                hideTimer.stop()
            }
            else if (dockModel.autoHide
                     && root.autoHideExpanded
                     && root.transientSurfaceCount === 0
                     && !root.launcherShortcutMode)
            {
                hideTimer.restart()
            }
        }
    }

    Timer
    {
        id: hideTimer
        interval: dockModel.autoHideDelay
        running: false
        onTriggered:
        {
            if (dockModel.autoHide
                && root.autoHideExpanded
                && root.transientSurfaceCount === 0
                && !dockHover.hovered)
            {
                root.autoHideExpanded = false
            }
        }
    }

    Connections
    {
        target: globalShortcutController

        function onLauncherModeChanged(active)
        {
            root.launcherShortcutMode = active
            if (active)
            {
                root.launcherShortcutWasHidden = !root.dockExpanded
                root.autoHideExpanded = true
                hideTimer.stop()
                root.setDockInputRegion(false)
            }
            else if (root.launcherShortcutWasHidden
                     && dockModel.autoHide
                     && root.transientSurfaceCount === 0)
            {
                root.autoHideExpanded = false
            }
            else if (dockModel.autoHide
                     && root.transientSurfaceCount === 0
                     && !dockHover.hovered)
            {
                hideTimer.restart()
            }

            root.launcherShortcutWasHidden = false
        }
    }

    Connections
    {
        target: dockModel

        function onAutoHideChanged()
        {
            root.autoHideExpanded = true
            root.setDockInputRegion(false)
            hideTimer.stop()
            if (dockModel.autoHide
                && !dockHover.hovered
                && !root.launcherShortcutMode)
                hideTimer.restart()
        }
    }

    // Keep the Wayland anchor stable while the visible panel moves between launchers.
    Window
    {
        id: previewPopup

        property Item current: null
        readonly property real inset: Maui.Style.space.small
        readonly property real maximumFrameHeight: Maui.Style.units.gridUnit * 11

        visible: false
        transientParent: root
        screen: root.screen
        flags: Qt.FramelessWindowHint | Qt.ToolTip
               | Qt.WindowDoesNotAcceptFocus | Qt.WindowTransparentForInput
        color: "transparent"
        Maui.Theme.colorSet: Maui.Theme.View
        Maui.Theme.inherit: false
        width: root.width
        height: Math.ceil(maximumFrameHeight + (current ? current.titleHeight : 0) + inset * 3)
        y: -height - Maui.Style.space.small

        function present(content)
        {
            releaseTimer.stop()
            current = content
            if (!visible)
            {
                layerShellHelper.configureQtPopupAnchor(previewPopup, 0, y)
                visible = true
            }
        }

        function dismiss()
        {
            releaseTimer.stop()
            visible = false
            current = null
        }

        onCurrentChanged: if (!current) visible = false

        // Bridge the space between icons and the next asynchronous capture.
        Timer
        {
            id: releaseTimer
            interval: root.launcherTransitionDuration
            onTriggered: previewPopup.dismiss()
        }

        Rectangle
        {
            id: previewPanel

            property rect bounds: previewPopup.current ? previewPopup.current.destination() : Qt.rect(0, 0, 0, 0)
            x: bounds.x
            width: bounds.width
            height: bounds.height
            anchors.bottom: parent.bottom

            Behavior on bounds
            {
                enabled: previewPopup.visible && previewPopup.current !== null
                PropertyAnimation
                {
                    duration: root.launcherTransitionDuration
                    easing.type: Easing.OutCubic
                }
            }

            radius: Maui.Style.radiusV + Maui.Style.space.tiny
            color: Qt.alpha(previewPopup.Maui.Theme.backgroundColor, 0.76)
            border.width: 1 / Screen.devicePixelRatio
            border.color: Qt.alpha(previewPopup.Maui.Theme.textColor, 0.10)
            layer.enabled: previewPopup.visible && GraphicsInfo.api !== GraphicsInfo.Software
            layer.effect: MultiEffect
            {
                autoPaddingEnabled: true
                shadowEnabled: false
            }
        }
    }

    Maui.WindowBlur
    {
        view: root
        geometry: Qt.rect(dockBackground.x, 0, dockBackground.width,
                         Math.max(1, root.height
                                  - (root.dockExpanded && dockModel.autoHide
                                     ? dockModel.edgeMargin
                                     : 0)))
        windowRadius: Maui.Style.radiusV + 6
        enabled: true
    }

    Rectangle
    {
        id: dockBackground

        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.alignWhenCentered: false
        width: root.presentationWidth
        opacity: 1
        transform: Translate { y: root.hiddenOffset }
        Maui.Theme.colorSet: Maui.Theme.Header
        Maui.Theme.inherit: false
        color: Qt.alpha(Maui.Theme.backgroundColor, 0.76)
        border.color: Qt.alpha(Maui.Theme.textColor, 0.14)
        border.width: 1
        anchors.bottomMargin: root.dockExpanded && dockModel.autoHide
                             ? dockModel.edgeMargin
                             : 0
        radius: Maui.Style.radiusV + 6

        Behavior on opacity { NumberAnimation { duration: 100 } }
    }

    Flickable
    {
        id: dockViewport

        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.left: dockBackground.left
        anchors.right: dockBackground.right
        transform: Translate { y: root.hiddenOffset }
        anchors.leftMargin: 10
        anchors.rightMargin: 10
        anchors.bottomMargin: root.dockExpanded && dockModel.autoHide
                              ? dockModel.edgeMargin
                              : 0
        clip: true
        contentWidth: Math.max(width,
                               dockContent.width + (root.launcherHoverInset * 2))
        contentHeight: height
        flickableDirection: Flickable.HorizontalFlick
        boundsBehavior: Flickable.StopAtBounds
        interactive: root.dockExpanded && contentWidth > width

        ScrollBar.horizontal: ScrollBar
        {
            policy: ScrollBar.AlwaysOff
        }

        Item
        {
            id: dockContent

            readonly property real spacing: Maui.Style.space.small
            readonly property real cellWidth: dockModel.iconSize + 8

            property bool hasUnpinnedLauncher: false

            // Coalesce model notifications and compute destinations once per change.
            function positionLaunchers()
            {
                let extent = 0
                let previous = null
                for (let i = 0; i < launcherRepeater.count; ++i)
                {
                    const item = launcherRepeater.itemAt(i)
                    if (!item || item.removing)
                        continue

                    if (previous)
                        extent += previous.pinned && !item.pinned ? spacing * 2 : spacing

                    item.x = extent
                    item.positioned = true
                    extent += cellWidth
                    previous = item
                }
                hasUnpinnedLauncher = previous !== null && !previous.pinned
                width = extent
            }

            onCellWidthChanged: Qt.callLater(positionLaunchers)
            onSpacingChanged: Qt.callLater(positionLaunchers)

            // The background and viewport follow this extent independently of the icons.
            Behavior on width
            {
                NumberAnimation
                {
                    duration: root.launcherTransitionDuration
                    easing.type: Easing.InOutCubic
                }
            }

            x: root.launcherHoverInset
               + Math.max(0,
                          (dockViewport.width - width
                           - (root.launcherHoverInset * 2)) / 2)
            y: Math.round((dockViewport.height - height) / 2)
            height: root.height - 8
            enabled: root.dockExpanded
            opacity: 1

            Behavior on opacity { NumberAnimation { duration: 100 } }

            Repeater
            {
                id: launcherRepeater
                model: dockModel
                onItemAdded: Qt.callLater(dockContent.positionLaunchers)
                onItemRemoved: Qt.callLater(dockContent.positionLaunchers)

                delegate: Item
                {
                    id: launcher

                    required property int index
                    required property string appId
                    required property string name
                    required property string iconName
                    required property bool running
                    required property bool active
                    required property bool pinned
                    required property int windowCount
                    required property string windowAddresses
                    required property bool launchable
                    required property bool launching
                    required property int activeWindowIndex
                    required property bool floating
                    required property int messageCount
                    required property bool removing
                    property real presence: 0
                    Component.onCompleted:
                    {
                        presence = Qt.binding(function() { return removing ? 0 : 1 })
                        if (removing)
                            Qt.callLater(dockModel.finishRemoval, appId)
                    }
                    required property bool separatorBefore
                    property real dragOffset: 0
                    property bool hoverSuppressed: false
                    readonly property bool visuallyHovered:
                        pointer.containsMouse && !hoverSuppressed
                    readonly property bool showMessageBadge:
                        pinned && messageCount > 0
                    readonly property bool showLauncherShortcutBadge:
                        root.launcherShortcutMode
                        && pinned
                        && launchable
                        && index < root.launcherShortcutCount
                    readonly property string launcherShortcutLabel:
                        index === root.launcherShortcutCount - 1
                        ? "0"
                        : String(index + 1)

                    property bool positioned: false
                    onIndexChanged: Qt.callLater(dockContent.positionLaunchers)
                    onPinnedChanged: Qt.callLater(dockContent.positionLaunchers)
                    onRemovingChanged: Qt.callLater(dockContent.positionLaunchers)

                    width: dockContent.cellWidth
                    height: dockContent.height
                    opacity: presence
                    enabled: !removing
                    scale: visuallyHovered ? 1.12 : 1.0
                    z: visuallyHovered ? 2 : 1
                    transform: Translate { x: launcher.dragOffset }

                    Behavior on x
                    {
                        enabled: launcher.positioned
                        NumberAnimation
                        {
                            duration: root.launcherTransitionDuration
                            easing.type: Easing.InOutCubic
                        }
                    }

                    Behavior on presence
                    {
                        NumberAnimation
                        {
                            duration: root.launcherTransitionDuration
                            easing.type: Easing.InOutCubic
                            onRunningChanged:
                            {
                                if (!running && launcher.removing && launcher.presence === 0)
                                    Qt.callLater(dockModel.finishRemoval, launcher.appId)
                            }
                        }
                    }

                    ToolSeparator
                    {
                        visible: launcher.separatorBefore && launcher.index > 0
                        opacity: launcher.removing && dockContent.hasUnpinnedLauncher ? 1 : launcher.presence
                        orientation: Qt.Vertical
                        parent: separatorLayer
                        x:
                        {
                            const previous = launcherRepeater.itemAt(launcher.index - 1)
                            // Coordinate mapping does not track the layout properties it reads internally.
                            const layoutGeometry = [dockContent.x, dockViewport.x,
                                                    dockViewport.contentX, separatorLayer.x,
                                                    launcher.x, launcher.width, launcher.dragOffset,
                                                    previous ? previous.x : 0,
                                                    previous ? previous.width : 0,
                                                    previous ? previous.dragOffset : 0]
                            const currentPoint = dockContent.mapToItem(separatorLayer,
                                    launcher.x + launcher.dragOffset, launcher.y)
                            const previousPoint = previous
                                    ? dockContent.mapToItem(separatorLayer,
                                            previous.x + previous.width + previous.dragOffset, previous.y)
                                    : currentPoint
                            return ((currentPoint.x + previousPoint.x) / 2) - (width / 2)
                        }
                        y:
                        {
                            const layoutGeometry = [dockContent.y, dockViewport.y,
                                                    dockViewport.contentY, separatorLayer.y,
                                                    launcher.y, launcher.height]
                            return dockContent.mapToItem(separatorLayer, launcher.x, launcher.y).y + 10
                        }
                        width: leftPadding + 1 + rightPadding
                        height: Math.max(1, launcher.height - 20)
                        z: 3
                        topPadding: 14
                        bottomPadding: 14
                        leftPadding: 14
                        rightPadding: 14

                        contentItem: Rectangle
                        {
                            color: Maui.Theme.textColor
                            opacity: 0.25
                        }

                    }

                Behavior on scale
                {
                    NumberAnimation
                    {
                        duration: 120
                        easing.type: Easing.OutCubic
                    }
                }

                Rectangle
                {
                    anchors.fill: parent
                    color: launcher.active
                           ? Qt.alpha(Maui.Theme.highlightColor, 0.18)
                           : launcher.visuallyHovered
                             ? Qt.alpha(Maui.Theme.textColor, 0.08)
                             : "transparent"
                    radius: Maui.Style.radiusV
                    Behavior on color
                    {
                        ColorAnimation
                        {
                            duration: root.launcherTransitionDuration
                            easing.type: Easing.InOutCubic
                        }
                    }
                }

                Maui.IconItem
                {
                    id: launcherIcon
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.verticalCenterOffset: launcher.running ? -2 : 0
                    width: dockModel.iconSize
                    height: dockModel.iconSize
                    iconSource: launcher.iconName
                    iconSizeHint: dockModel.iconSize
                    color: Maui.Theme.textColor
                }

                Maui.Badge
                {
                    id: launcherShortcutBadge

                    anchors.centerIn: launcherIcon
                    visible: launcher.showLauncherShortcutBadge
                    enabled: false
                    z: 4
                    text: launcher.launcherShortcutLabel
                    font.weight: Font.Bold
                    flat: true
                    color: Maui.Theme.highlightColor
                    Maui.Controls.status: Maui.Controls.Normal
                }

                Item
                {
                    id: launchIndicator

                    property real arcStart: -Math.PI / 2
                    property real arcSpan: Math.PI * 0.35

                    anchors.centerIn: parent
                    width: Math.max(18, Math.min(30, dockModel.iconSize * 0.52))
                    height: width
                    visible: launcher.launching

                    Canvas
                    {
                        id: launchCanvas

                        anchors.fill: parent

                        onPaint:
                        {
                            const context = getContext("2d")
                            const center = width / 2
                            const lineWidth = Math.max(1.5, width / 12)
                            const outlineWidth = lineWidth + 2.5
                            const radius = center - (outlineWidth / 2)

                            context.reset()
                            context.lineCap = "round"
                            context.beginPath()
                            context.lineWidth = outlineWidth
                            context.strokeStyle = Qt.alpha(Maui.Theme.backgroundColor, 0.30)
                            context.arc(center,
                                        center,
                                        radius,
                                        launchIndicator.arcStart,
                                        launchIndicator.arcStart + launchIndicator.arcSpan)
                            context.stroke()

                            context.beginPath()
                            context.lineWidth = lineWidth
                            context.strokeStyle = Maui.Theme.textColor
                            context.arc(center,
                                        center,
                                        radius,
                                        launchIndicator.arcStart,
                                        launchIndicator.arcStart + launchIndicator.arcSpan)
                            context.stroke()
                        }

                        Connections
                        {
                            target: launchIndicator

                            function onArcStartChanged()
                            {
                                launchCanvas.requestPaint()
                            }

                            function onArcSpanChanged()
                            {
                                launchCanvas.requestPaint()
                            }
                        }
                    }

                    NumberAnimation on arcStart
                    {
                        from: -Math.PI / 2
                        to: (Math.PI * 3) / 2
                        duration: 900
                        loops: Animation.Infinite
                        running: launcher.launching
                    }

                    SequentialAnimation on arcSpan
                    {
                        loops: Animation.Infinite
                        running: launcher.launching

                        NumberAnimation
                        {
                            from: Math.PI * 0.35
                            to: Math.PI * 1.75
                            duration: 520
                            easing.type: Easing.InOutCubic
                        }

                        NumberAnimation
                        {
                            from: Math.PI * 1.75
                            to: Math.PI * 0.35
                            duration: 420
                            easing.type: Easing.InOutCubic
                        }
                    }
                }

                Row
                {
                    id: windowIndicators

                    readonly property int visibleActiveIndex:
                        launcher.activeWindowIndex < 0
                        ? -1
                        : Math.min(launcher.activeWindowIndex, 2)

                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: 2
                    anchors.horizontalCenter: parent.horizontalCenter
                    spacing: 3
                    visible: launcher.running

                    Repeater
                    {
                        model: launcher.windowCount > 3
                               ? 1
                               : launcher.windowCount

                        Rectangle
                        {
                            required property int index
                            width: launcher.windowCount > 3
                                   ? (launcher.active ? 12 : 5)
                                   : index === windowIndicators.visibleActiveIndex
                                     ? 12
                                     : 5
                            height: 3
                            radius: 2
                            color: Maui.Theme.highlightColor

                            Behavior on width
                            {
                                NumberAnimation
                                {
                                    duration: root.launcherTransitionDuration
                                    easing.type: Easing.InOutCubic
                                }
                            }
                        }
                    }
                }

                ToolButton
                {
                    id: windowCountBadge

                    anchors.top: parent.top
                    anchors.left: launcher.showMessageBadge ? parent.left : undefined
                    anchors.right: launcher.showMessageBadge ? undefined : parent.right
                    anchors.margins: 2
                    visible: launcher.windowCount > 3
                    text: String(launcher.windowCount)
                    display: ToolButton.TextOnly
                    hoverEnabled: false
                    focusPolicy: Qt.NoFocus
                    font.bold: true
                    font.pointSize: Maui.Style.fontSizes.small
                    ToolTip.visible: false
                    ToolTip.text: ""

                    background: Rectangle
                    {
                        color: Maui.Theme.alternateBackgroundColor
                        radius: Maui.Style.radiusV
                    }
                }

                Maui.Badge
                {
                    id: messageCountBadge

                    anchors.top: parent.top
                    anchors.right: parent.right
                    anchors.margins: 2
                    visible: launcher.showMessageBadge
                    text: launcher.messageCount > 99
                          ? "99+"
                          : String(launcher.messageCount)
                    enabled: false
                    padding: Maui.Style.space.tiny / 2
                    Maui.Controls.status: Maui.Controls.Negative
                }

                MouseArea
                {
                    id: pointer

                    anchors.fill: parent
                    hoverEnabled: true
                    acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
                    cursorShape: reorderDrag.active ? Qt.ClosedHandCursor : Qt.PointingHandCursor

                    onClicked: (mouse) =>
                    {
                        if (mouse.button === Qt.RightButton)
                            contextMenu.openFromLauncher()
                        else if (mouse.button === Qt.MiddleButton)
                            dockModel.launchNew(launcher.index)
                        else
                            dockModel.trigger(launcher.index)
                    }
                }

                DragHandler
                {
                    id: reorderDrag

                    enabled: launcher.pinned
                    target: null
                    acceptedButtons: Qt.LeftButton
                    xAxis.enabled: true
                    yAxis.enabled: false

                    onActiveTranslationChanged:
                    {
                        if (active)
                            launcher.dragOffset = activeTranslation.x
                    }

                    onActiveChanged:
                    {
                        if (active)
                            return

                        const offset = launcher.dragOffset
                        launcher.dragOffset = 0
                        if (Math.abs(offset) < 8)
                            return

                        const cellWidth = launcher.width + dockContent.spacing
                        const targetRow = Math.round((launcher.x + offset) / cellWidth)
                        dockModel.movePinned(launcher.index, targetRow)
                    }
                }

                readonly property bool hoverActive: root.visible && root.dockExpanded
                                                    && launcher.visuallyHovered && !pointer.pressed
                                                    && !reorderDrag.active && !dockViewport.moving
                                                    && !launcher.removing && launcher.name.length > 0
                                                    && root.transientSurfaceCount === 0

                onHoverActiveChanged: if (hoverActive && !running) previewPopup.dismiss()

                function hoverPopupX(popupWidth)
                {
                    // Track layout changes that mapToItem does not observe.
                    const geometry = [dockViewport.x, dockViewport.contentX, dockContent.x,
                                      launcher.x, launcher.width, popupAnchorMarker.x]
                    const center = popupAnchorMarker.mapToItem(root.contentItem, 0, 0)
                    return Math.round(Math.max(0, Math.min(root.width - popupWidth, center.x - popupWidth / 2)))
                }

                Window
                {
                    id: launcherTip

                    readonly property real inset: 1 / Screen.devicePixelRatio
                    readonly property int targetX: showTip ? launcher.hoverPopupX(width) : 0
                    readonly property int targetY: -height - Maui.Style.space.small

                    transientParent: root
                    screen: root.screen
                    flags: Qt.ToolTip | Qt.FramelessWindowHint
                           | Qt.WindowDoesNotAcceptFocus | Qt.WindowTransparentForInput
                    color: "transparent"
                    readonly property bool showTip: launcher.hoverActive && !previewContent.requested && !previewPopup.current
                    onShowTipChanged:
                    {
                        if (showTip)
                            Qt.callLater(function() {
                                if (!launcherTip.showTip)
                                    return

                                layerShellHelper.configureQtPopupAnchor(launcherTip, launcherTip.targetX,
                                                                       launcherTip.targetY)
                                launcherTip.visible = true
                            })
                        else
                            visible = false
                    }

                    width: Math.min(root.width, Math.ceil(tipLabel.implicitWidth + inset * 2))
                    height: Math.ceil(tipLabel.implicitHeight + inset * 2)
                    x: targetX
                    y: targetY

                    Label
                    {
                        id: tipLabel

                        anchors.fill: parent
                        anchors.margins: launcherTip.inset
                        padding: Maui.Style.space.small
                        Maui.Theme.colorSet: Maui.Theme.Tooltip
                        Maui.Theme.inherit: false
                        text: launcher.name
                        textFormat: Text.PlainText
                        renderType: Text.CurveRendering
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        elide: Text.ElideRight
                        color: Maui.Theme.textColor

                        background: Rectangle
                        {
                            radius: Maui.Style.radiusV
                            color: tipLabel.Maui.Theme.backgroundColor
                            border.width: launcherTip.inset
                            border.color: Qt.alpha(tipLabel.Maui.Theme.textColor, 0.10)
                        }

                        layer.enabled: visible && GraphicsInfo.api !== GraphicsInfo.Software
                        layer.effect: MultiEffect
                        {
                            autoPaddingEnabled: true
                            shadowEnabled: false
                        }
                    }
                }

                Item
                {
                    id: previewContent

                    parent: previewPanel
                    anchors.fill: parent
                    opacity: previewPopup.current === previewContent ? 1 : 0

                    Behavior on opacity
                    {
                        enabled: previewPopup.visible && previewPopup.current !== null
                        NumberAnimation { duration: root.launcherTransitionDuration }
                    }

                    readonly property bool requested: launcher.hoverActive && launcher.running
                                                      && launcher.windowAddresses.length > 0 && previews.previewWidth > 0
                    property size frameSize: Qt.size(0, 0)
                    readonly property bool retainFrames: requested || previewPopup.current === previewContent || opacity > 0
                    readonly property real titleHeight: previewTitle.implicitHeight

                    function destination()
                    {
                        const width = Math.min(root.width, Math.ceil(Math.max(previewTitle.implicitWidth,
                                                                             frameSize.width) + previewPopup.inset * 2))
                        const height = Math.ceil(titleHeight + frameSize.height + previewPopup.inset * 3)
                        return Qt.rect(launcher.hoverPopupX(width), 0, width, height)
                    }

                    // A hidden window has no layout pass yet. Measure each completed capture directly.
                    function updateFrames()
                    {
                        let w = 0
                        let h = 0
                        for (let i = 0; retainFrames && i < previewRepeater.count; ++i)
                        {
                            const image = previewRepeater.itemAt(i)
                            if (!image || !image.hasFrame)
                                continue

                            w += (w > 0 ? previews.spacing : 0) + image.width
                            h = Math.max(h, image.height)
                        }
                        frameSize = Qt.size(w, h)
                    }

                    onRequestedChanged:
                    {
                        if (requested && frameSize.height > 0)
                            previewPopup.present(previewContent)
                        else if (!requested && previewPopup.current === previewContent)
                        {
                            if (pointer.pressed || reorderDrag.active || dockViewport.moving || launcher.removing)
                                previewPopup.dismiss()
                            else
                                releaseTimer.restart()
                        }
                    }

                    onFrameSizeChanged:
                    {
                        if (requested && frameSize.height > 0)
                            previewPopup.present(previewContent)
                        else if (requested && previewPopup.current === previewContent)
                            previewPopup.dismiss()
                    }

                    Label
                    {
                        id: previewTitle

                        anchors.top: parent.top
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.margins: previewPopup.inset
                        text: launcher.name
                        textFormat: Text.PlainText
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        color: previewPopup.Maui.Theme.textColor
                    }

                    Row
                    {
                        id: previews

                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.top: previewTitle.bottom
                        anchors.topMargin: previewPopup.inset
                        transformOrigin: Item.Top
                        scale: Math.min(1, Math.max(0, parent.width - previewPopup.inset * 2) / Math.max(1, width),
                                        Math.max(0, parent.height - y - previewPopup.inset) / Math.max(1, height))
                        spacing: Maui.Style.space.small
                        readonly property real availableWidth: root.width - 2 * previewPopup.inset
                                                               - spacing * Math.max(0, launcher.windowCount - 1)
                        readonly property real previewWidth: Math.min(Maui.Style.units.gridUnit * 16,
                                                                     availableWidth / Math.max(1, launcher.windowCount))

                        Repeater
                        {
                            id: previewRepeater
                            onItemAdded: Qt.callLater(previewContent.updateFrames)
                            onItemRemoved: Qt.callLater(previewContent.updateFrames)
                            model: previewContent.retainFrames
                                   ? launcher.windowAddresses.split(",") : []
                            delegate: Image
                            {
                                id: previewImage

                                required property string modelData
                                readonly property bool hasFrame: status === Image.Ready && implicitWidth > 1
                                source: "image://windowpreview/" + modelData
                                sourceSize.width: Math.floor(previews.previewWidth * Screen.devicePixelRatio)
                                sourceSize.height: Math.ceil(previewPopup.maximumFrameHeight * Screen.devicePixelRatio)
                                asynchronous: true
                                cache: false
                                visible: hasFrame
                                onWidthChanged: Qt.callLater(previewContent.updateFrames)
                                onHeightChanged: Qt.callLater(previewContent.updateFrames)
                                width: hasFrame ? implicitWidth / Screen.devicePixelRatio : 0
                                height: hasFrame ? implicitHeight / Screen.devicePixelRatio : 0
                                fillMode: Image.PreserveAspectFit

                                layer.enabled: hasFrame && Maui.Style.radiusV > 0 && GraphicsInfo.api !== GraphicsInfo.Software
                                layer.effect: MultiEffect
                                {
                                    maskEnabled: true
                                    maskThresholdMin: 0.5
                                    maskSpreadAtMin: 1.0
                                    maskSource: ShaderEffectSource
                                    {
                                        sourceItem: Rectangle
                                        {
                                            width: previewImage.width
                                            height: previewImage.height
                                            radius: Maui.Style.radiusV
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                Item
                {
                    id: popupAnchorMarker

                    x: Math.round((launcher.width - width) / 2)
                    y: 0
                    width: 1
                    height: 1
                    visible: true

                    Rectangle
                    {
                        anchors.fill: parent
                        visible: false
                        color: "#ff3b30"
                    }
                }

                Timer
                {
                    id: popupHoverRestoreTimer

                    interval: 160
                    onTriggered: launcher.hoverSuppressed = false
                }

                Window
                {
                    id: contextMenu

                    property int geometryRevision: 0

                    visible: false
                    screen: root.screen
                    width: 224
                    height: contextMenuColumn.implicitHeight + 12
                    color: "transparent"
                    flags: Qt.FramelessWindowHint | Qt.Popup
                    transientParent: root
                    title: i18n("%1 actions", launcher.name)
                    Maui.Theme.colorSet: Maui.Theme.View
                    Maui.Theme.inherit: false

                    function anchorPointInDock()
                    {
                        if (!popupAnchorMarker.mapToItem)
                            return null

                        const point = popupAnchorMarker.mapToItem(root.contentItem, 0, 0)
                        if (point && isFinite(point.x) && isFinite(point.y))
                            return point

                        return null
                    }

                    function dockOriginInScreen()
                    {
                        const geometry = screenGeometry()
                        const bottomMargin = dockModel.autoHide
                                ? 0
                                : dockModel.edgeMargin
                        return Qt.point(geometry.x + ((geometry.width - root.width) / 2),
                                        geometry.y + geometry.height
                                        - bottomMargin - root.height)
                    }

                    function screenGeometry()
                    {
                        const targetScreen = root.screen
                        if (targetScreen && targetScreen.geometry
                                && targetScreen.geometry.width > 0
                                && targetScreen.geometry.height > 0)
                            return targetScreen.geometry

                        return Qt.rect(0, 0, Screen.width, Screen.height)
                    }

                    x:
                    {
                        const revision = geometryRevision
                        const geometry = screenGeometry()
                        const anchorPoint = anchorPointInDock()
                        const dockOrigin = dockOriginInScreen()
                        const desiredX = anchorPoint
                                ? anchorPoint.x - (width / 2)
                                : (root.width - width) / 2
                        const originX = dockOrigin ? dockOrigin.x : geometry.x
                        const minimumX = geometry.x - originX + 8
                        const maximumX = Math.max(minimumX,
                                                  geometry.x + geometry.width
                                                  - originX - width - 8)
                        return Math.round(Math.max(minimumX,
                                                  Math.min(maximumX, desiredX)))
                    }

                    y:
                    {
                        const revision = geometryRevision
                        const geometry = screenGeometry()
                        const anchorPoint = anchorPointInDock()
                        const dockOrigin = dockOriginInScreen()
                        const dockTop = anchorPoint ? anchorPoint.y : 0
                        const originY = dockOrigin ? dockOrigin.y : geometry.y
                        const minimumY = geometry.y - originY
                        return Math.round(Math.max(minimumY, dockTop - height - 3))
                    }

                    function openFromLauncher()
                    {
                        popupHoverRestoreTimer.stop()
                        launcher.hoverSuppressed = true
                        geometryRevision += 1
                        Qt.callLater(function() {
                            contextMenu.visible = true
                            contextMenu.requestActivate()
                        })
                    }

                    onVisibleChanged:
                    {
                        if (visible)
                        {
                            root.transientSurfaceCount += 1
                        }
                        else
                        {
                            root.transientSurfaceCount = Math.max(0,
                                                                  root.transientSurfaceCount - 1)
                            popupHoverRestoreTimer.restart()
                        }
                    }

                    Rectangle
                    {
                        anchors.fill: parent
                        color: contextMenu.Maui.Theme.backgroundColor
                        border.color: Qt.alpha(contextMenu.Maui.Theme.textColor, 0.10)
                        border.width: 1
                        radius: Maui.Style.radiusV
                    }

                    Column
                    {
                        id: contextMenuColumn

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.leftMargin: 6
                        anchors.rightMargin: 6

                        MenuItem
                        {
                            width: parent.width
                            text: i18n("Open New Window")
                            icon.name: "window-new"
                            enabled: launcher.launchable
                            onTriggered:
                            {
                                contextMenu.close()
                                dockModel.launchNew(launcher.index)
                            }
                        }

                        MenuItem
                        {
                            width: parent.width
                            text: launcher.pinned
                                  ? i18n("Unpin Launcher")
                                  : i18n("Pin Launcher")
                            icon.name: launcher.pinned ? "window-unpin" : "window-pin"
                            onTriggered:
                            {
                                contextMenu.close()
                                dockModel.togglePinned(launcher.index)
                            }
                        }

                        MenuItem
                        {
                            width: parent.width
                            visible: launcher.running
                            enabled: dockModel.tilingEnabled
                            text: launcher.floating
                                  ? i18n("Tile Window")
                                  : i18n("Untile Window")
                            icon.name: launcher.floating ? "window-pin" : "window-unpin"
                            onTriggered:
                            {
                                contextMenu.close()
                                dockModel.toggleFloating(launcher.index)
                            }
                        }

                        MenuItem
                        {
                            width: parent.width
                            visible: launcher.running
                            text: i18n("Close Window")
                            icon.name: "window-close"
                            onTriggered:
                            {
                                contextMenu.close()
                                dockModel.closeWindows(launcher.index)
                            }
                        }
                    }
                }

                }
            }
        }
    }

        Item
        {
            id: separatorLayer

            anchors.fill: dockViewport
            transform: Translate { y: root.hiddenOffset }
            z: 4
            opacity: dockContent.opacity
        }
}
