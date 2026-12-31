import QtQuick
import QtQuick.Controls
import Quickshell
import Quickshell.Io
import Quickshell.Wayland
import qs.Commons
import qs.Commons as Commons
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.osk"

  readonly property color foreground: bar ? bar.foreground : Commons.Color.popups.text
  readonly property color dim: Qt.darker(foreground, 1.45)
  readonly property color accent: Commons.Color.accent
  readonly property color okColor: "#3DDC84"
  readonly property string fontFamily: bar ? bar.fontFamily : Style.font.family

  // Popup settings menu
  property bool menuOpened: false

  // Live OSK state synced with /usr/local/bin/o3-osk
  property bool oskVisible: false
  property string oskMode: "floating"    // "floating" | "docked"
  property bool autoPopup: true
  property bool fabEnabled: true
  property int floatX: 200
  property int floatY: 380

  // Keyboard interactive states
  property string keyLayer: "abc"        // "abc" | "123" | "fn"
  property int shiftMode: 0              // 0=off, 1=one-shot, 2=caps-lock
  property bool ctrlHeld: false
  property bool altHeld: false
  property bool superHeld: false
  property bool imeChinese: false
  property double lastShiftTapMs: 0
  property int repeatKeyCode: -1

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  function openMenu() {
    if (root.bar) root.bar.activePopout = root
    root.menuOpened = true
    refreshState()
  }

  function closeMenu() {
    root.menuOpened = false
    if (root.bar && root.bar.activePopout === root) root.bar.activePopout = null
  }

  function applyState(text) {
    try {
      var d = JSON.parse(String(text || "").trim())
      if (!d) return
      root.oskVisible = !!d.visible
      root.oskMode = (d.mode === "docked") ? "docked" : "floating"
      root.autoPopup = d.auto_popup !== false
      root.fabEnabled = d.fab_enabled !== false
      if (!dragState.dragging) {
        if (typeof d.float_x === "number") root.floatX = Math.max(8, Math.round(d.float_x))
        if (typeof d.float_y === "number") root.floatY = Math.max(36, Math.round(d.float_y))
      }
      if (!root.oskVisible) resetModifiers()
    } catch (e) {}
  }

  function refreshState() {
    if (stateProc.running) return
    stateProc.buf = ""
    stateProc.running = true
  }

  function runOskCmd(args) {
    cmdProc.buf = ""
    cmdProc.command = ["/usr/local/bin/o3-osk"].concat(args)
    cmdProc.running = false
    cmdProc.running = true
  }

  function sendVkbd(line) {
    if (!vkbdProc.running) {
      vkbdProc.running = true
    }
    try {
      vkbdProc.write(line + "\n")
    } catch (e) {}
  }

  function activeModMask() {
    var m = 0
    if (root.shiftMode > 0) m |= 1
    if (root.ctrlHeld) m |= 4
    if (root.altHeld) m |= 8
    if (root.superHeld) m |= 64
    return m
  }

  function resetModifiers() {
    // Only send a RESET when a modifier is actually held: this is called on
    // every 220 ms status poll while the OSK is hidden, and each virtual
    // keyboard modifiers event resets Hyprland's idle timers.
    if (root.shiftMode === 0 && !root.ctrlHeld && !root.altHeld && !root.superHeld)
      return
    root.shiftMode = 0
    root.ctrlHeld = false
    root.altHeld = false
    root.superHeld = false
    sendVkbd("RESET")
  }

  function tapKey(code, extraMod) {
    var mod = activeModMask() | (extraMod || 0)
    if (mod > 0) {
      sendVkbd("CHORD " + mod + " " + code)
    } else {
      sendVkbd("TAP " + code)
    }
    // Consume one-shot modifiers after a regular key
    if (root.shiftMode === 1) root.shiftMode = 0
    if (root.ctrlHeld) root.ctrlHeld = false
    if (root.altHeld) root.altHeld = false
    if (root.superHeld) root.superHeld = false
  }

  function tapShift() {
    var now = Date.now()
    if (root.shiftMode === 1 && (now - root.lastShiftTapMs) < 380) {
      root.shiftMode = 2
    } else if (root.shiftMode > 0) {
      root.shiftMode = 0
    } else {
      root.shiftMode = 1
    }
    root.lastShiftTapMs = now
  }

  function refreshImeState() {
    if (imeStateProc.running) return
    imeStateProc.buf = ""
    imeStateProc.running = true
  }

  function toggleIme() {
    imeToggleProc.buf = ""
    imeToggleProc.running = false
    imeToggleProc.running = true
  }

  QtObject {
    id: dragState
    property bool dragging: false
    property real startGlobalX: 0
    property real startGlobalY: 0
    property int startFloatX: 0
    property int startFloatY: 0
  }

  // Zero-fork persistent Wayland virtual_keyboard_v1 injector
  Process {
    id: vkbdProc
    command: ["/usr/local/bin/o3-vkbd", "--stdin"]
    stdinEnabled: true
    running: true
    onExited: vkbdRestartTimer.start()
  }

  Timer {
    id: vkbdRestartTimer
    interval: 1500
    repeat: false
    onTriggered: vkbdProc.running = true
  }

  // Sync live OSK state (supports external toggles via SUPER+K or o3-osk-watch touch auto-popup)
  Timer {
    id: statePollTimer
    interval: 220
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: root.refreshState()
  }

  Process {
    id: stateProc
    property string buf: ""
    command: ["/usr/local/bin/o3-osk", "status-json"]
    stdout: SplitParser { onRead: data => stateProc.buf += data }
    onExited: root.applyState(stateProc.buf)
  }

  Process {
    id: cmdProc
    property string buf: ""
    stdout: SplitParser { onRead: data => cmdProc.buf += data }
    onExited: root.applyState(cmdProc.buf)
  }

  Process {
    id: imeStateProc
    property string buf: ""
    command: ["fcitx5-remote"]
    stdout: SplitParser { onRead: data => imeStateProc.buf += data }
    onExited: {
      var st = String(imeStateProc.buf || "").trim()
      root.imeChinese = (st === "2")
    }
  }

  Process {
    id: imeToggleProc
    property string buf: ""
    command: ["sh", "-c", "fcitx5-remote -t; fcitx5-remote"]
    stdout: SplitParser { onRead: data => imeToggleProc.buf += data }
    onExited: {
      var st = String(imeToggleProc.buf || "").trim()
      root.imeChinese = (st === "2")
    }
  }

  Timer {
    id: imePollTimer
    interval: 800
    running: root.oskVisible
    repeat: true
    triggeredOnStart: true
    onTriggered: root.refreshImeState()
  }

  // Key hold-to-repeat timer (Backspace / Arrows)
  Timer {
    id: repeatDelayTimer
    interval: 340
    repeat: false
    onTriggered: repeatTickTimer.start()
  }

  Timer {
    id: repeatTickTimer
    interval: 55
    repeat: true
    onTriggered: {
      if (root.repeatKeyCode >= 0) root.tapKey(root.repeatKeyCode, 0)
    }
  }

  Connections {
    target: root.bar
    ignoreUnknownSignals: true
    function onActivePopoutChanged() {
      if (root.menuOpened && root.bar && root.bar.activePopout !== root) {
        root.menuOpened = false
      }
    }
  }

  // Top-bar keyboard icon
  Component {
    id: kbdIconComponent
    Item {
      width: 22
      height: 22
      Canvas {
        anchors.fill: parent
        antialiasing: true
        readonly property color fgColor: root.oskVisible
          ? root.okColor
          : ((button.active && button.useActiveColor) ? button.foreground : root.dim)
        onFgColorChanged: requestPaint()
        Component.onCompleted: requestPaint()
        onPaint: {
          var ctx = getContext("2d")
          ctx.clearRect(0, 0, width, height)
          var c = String(fgColor)
          ctx.strokeStyle = c
          ctx.fillStyle = c
          ctx.lineWidth = 1.5
          ctx.lineJoin = "round"
          // Outer keyboard frame
          ctx.beginPath()
          ctx.roundedRect(2.2, 5.2, 17.6, 11.6, 2.2)
          ctx.stroke()
          // Key dots row 1 & 2
          for (var i = 0; i < 5; i++) {
            ctx.fillRect(4.5 + i * 2.8, 7.6, 1.8, 1.6)
            ctx.fillRect(4.5 + i * 2.8, 10.4, 1.8, 1.6)
          }
          // Spacebar
          ctx.fillRect(6.5, 13.4, 9.0, 1.6)
        }
      }
    }
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    iconComponent: kbdIconComponent
    active: root.oskVisible || root.menuOpened
    tooltipText: "触控虚拟键盘 (兼容中文拼音)\n左键: 显示/隐藏键盘 · 右键: 悬浮/停靠与自动弹起设置"
    onPressed: function(btn) {
      if (btn === Qt.RightButton) {
        root.menuOpened ? root.closeMenu() : root.openMenu()
      } else {
        root.closeMenu()
        root.runOskCmd(["toggle"])
      }
    }
  }

  // Right-click settings popout
  PopupCard {
    id: settingsCard
    anchorItem: button
    bar: root.bar
    owner: root
    open: root.menuOpened
    contentWidth: settingsCard.fittedContentWidth(Style.space(260))
    contentHeight: settingsCard.fittedContentHeight(settingsCol.implicitHeight)

    Column {
      id: settingsCol
      width: parent.width
      spacing: Style.space(8)

      Text {
        text: "触控键盘设置 (fcitx5)"
        color: root.foreground
        font.family: root.fontFamily
        font.pixelSize: Math.round(Style.font.size)
        font.weight: Font.DemiBold
      }

      // Mode switcher
      Row {
        width: parent.width
        spacing: Style.space(6)
        Repeater {
          model: [
            { id: "floating", label: "悬浮拖拽" },
            { id: "docked",   label: "底部停靠" }
          ]
          Rectangle {
            readonly property bool selected: root.oskMode === modelData.id
            width: (settingsCol.width - Style.space(6)) / 2
            height: Style.space(28)
            radius: Style.space(6)
            color: selected ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.24) : Qt.rgba(1, 1, 1, 0.06)
            border.width: 1
            border.color: selected ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)
            Text {
              anchors.centerIn: parent
              text: modelData.label
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: Math.round(Style.font.size - 2)
            }
            MouseArea {
              anchors.fill: parent
              cursorShape: Qt.PointingHandCursor
              onClicked: root.runOskCmd(["mode", modelData.id])
            }
          }
        }
      }

      // Auto-popup toggle
      Rectangle {
        width: settingsCol.width
        height: Style.space(30)
        radius: Style.space(6)
        color: root.autoPopup ? Qt.rgba(0.24, 0.86, 0.52, 0.15) : Qt.rgba(1, 1, 1, 0.05)
        border.width: 1
        border.color: root.autoPopup ? Qt.rgba(0.24, 0.86, 0.52, 0.50) : Qt.rgba(1, 1, 1, 0.10)
        Text {
          anchors.centerIn: parent
          text: "触摸输入框自动弹出: " + (root.autoPopup ? "开" : "关")
          color: root.autoPopup ? root.okColor : root.dim
          font.family: root.fontFamily
          font.pixelSize: Math.round(Style.font.size - 2)
        }
        MouseArea {
          anchors.fill: parent
          cursorShape: Qt.PointingHandCursor
          onClicked: root.runOskCmd(["toggle-auto"])
        }
      }

      // Floating quick-summon pill toggle
      Rectangle {
        width: settingsCol.width
        height: Style.space(30)
        radius: Style.space(6)
        color: root.fabEnabled ? Qt.rgba(0.24, 0.86, 0.52, 0.15) : Qt.rgba(1, 1, 1, 0.05)
        border.width: 1
        border.color: root.fabEnabled ? Qt.rgba(0.24, 0.86, 0.52, 0.50) : Qt.rgba(1, 1, 1, 0.10)
        Text {
          anchors.centerIn: parent
          text: "右下角悬浮唤起标: " + (root.fabEnabled ? "开" : "关")
          color: root.fabEnabled ? root.okColor : root.dim
          font.family: root.fontFamily
          font.pixelSize: Math.round(Style.font.size - 2)
        }
        MouseArea {
          anchors.fill: parent
          cursorShape: Qt.PointingHandCursor
          onClicked: root.runOskCmd(["toggle-fab"])
        }
      }

      // Show/Hide button
      Rectangle {
        width: settingsCol.width
        height: Style.space(30)
        radius: Style.space(6)
        color: Qt.rgba(1, 1, 1, 0.10)
        border.width: 1
        border.color: Qt.rgba(1, 1, 1, 0.18)
        Text {
          anchors.centerIn: parent
          text: root.oskVisible ? "收起键盘" : "立即弹出键盘"
          color: root.foreground
          font.family: root.fontFamily
          font.pixelSize: Math.round(Style.font.size - 2)
          font.weight: Font.Medium
        }
        MouseArea {
          anchors.fill: parent
          cursorShape: Qt.PointingHandCursor
          onClicked: {
            root.closeMenu()
            root.runOskCmd(["toggle"])
          }
        }
      }
    }
  }

  // =========================================================================
  // 1. Floating Quick-Summon Keyboard Pill (bottom-right, never steals focus)
  // =========================================================================
  PanelWindow {
    id: fabWindow
    visible: root.fabEnabled && !root.oskVisible
    color: "transparent"
    WlrLayershell.layer: WlrLayer.Overlay
    WlrLayershell.keyboardFocus: WlrKeyboardFocus.None
    WlrLayershell.exclusionMode: ExclusionMode.Ignore
    WlrLayershell.namespace: "o3-osk-fab"
    anchors {
      right: true
      bottom: true
    }
    margins {
      right: 16
      bottom: 20
    }
    implicitWidth: 44
    implicitHeight: 44

    Rectangle {
      anchors.fill: parent
      radius: 22
      color: fabMouse.pressed
        ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.85)
        : Qt.rgba(0.10, 0.11, 0.14, 0.76)
      border.width: 1
      border.color: Qt.rgba(1, 1, 1, 0.22)

      Canvas {
        anchors.centerIn: parent
        width: 22
        height: 22
        antialiasing: true
        onPaint: {
          var ctx = getContext("2d")
          ctx.clearRect(0, 0, width, height)
          ctx.strokeStyle = "#F0F4F8"
          ctx.fillStyle = "#F0F4F8"
          ctx.lineWidth = 1.5
          ctx.beginPath()
          ctx.roundedRect(2.0, 5.0, 18.0, 12.0, 2.4)
          ctx.stroke()
          for (var i = 0; i < 5; i++) {
            ctx.fillRect(4.3 + i * 2.9, 7.6, 1.8, 1.6)
            ctx.fillRect(4.3 + i * 2.9, 10.4, 1.8, 1.6)
          }
          ctx.fillRect(6.5, 13.4, 9.0, 1.6)
        }
      }

      MouseArea {
        id: fabMouse
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: root.runOskCmd(["show"])
      }
    }
  }

  // =========================================================================
  // 2. Main Dual-Mode Virtual Keyboard Overlay (Floating / Docked)
  // =========================================================================
  PanelWindow {
    id: oskWindow
    visible: root.oskVisible
    color: "transparent"
    WlrLayershell.layer: WlrLayer.Overlay
    WlrLayershell.keyboardFocus: WlrKeyboardFocus.None
    WlrLayershell.exclusionMode: ExclusionMode.Ignore
    WlrLayershell.namespace: "o3-osk-keyboard"

    readonly property bool isFloating: root.oskMode === "floating"
    readonly property int panelW: isFloating ? 660 : 900
    readonly property int panelH: isFloating ? 308 : 336

    anchors {
      left: isFloating
      top: isFloating
      bottom: !isFloating
    }
    margins {
      left: isFloating ? root.floatX : 0
      top: isFloating ? root.floatY : 0
      bottom: isFloating ? 0 : 10
    }
    implicitWidth: panelW
    implicitHeight: panelH

    // Reusable keycap component
    Component {
      id: keyCapComp
      Rectangle {
        id: cap
        property string label: ""
        property string shiftLabel: ""
        property int keyCode: -1
        property int extraMod: 0
        property real weight: 1.0
        property bool activeState: false
        property bool special: false
        property bool repeatable: false
        property string action: ""     // "shift" | "ctrl" | "alt" | "super" | "layer_abc" | "layer_123" | "layer_fn" | "ime" | "hide" | ""

        readonly property string shownLabel: {
          if (root.keyLayer === "abc" && keyCode >= 16 && keyCode <= 50 && shiftLabel.length === 0) {
            return root.shiftMode > 0 ? label.toUpperCase() : label.toLowerCase()
          }
          if (shiftLabel.length > 0 && root.shiftMode > 0) return shiftLabel
          return label
        }

        height: keyArea.rowHeight
        radius: 7
        color: keyTouch.pressed
          ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.78)
          : (activeState
              ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.36)
              : (special ? Qt.rgba(1, 1, 1, 0.12) : Qt.rgba(1, 1, 1, 0.08)))
        border.width: 1
        border.color: activeState
          ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.85)
          : Qt.rgba(1, 1, 1, 0.14)

        Text {
          anchors.centerIn: parent
          text: cap.shownLabel
          color: "#F5F7FA"
          font.family: root.fontFamily
          font.pixelSize: cap.shownLabel.length > 2 ? 12 : (oskWindow.isFloating ? 15 : 16)
          font.weight: special ? Font.Medium : Font.Normal
        }

        MouseArea {
          id: keyTouch
          anchors.fill: parent
          onPressed: {
            if (cap.action === "shift") {
              root.tapShift()
            } else if (cap.action === "ctrl") {
              root.ctrlHeld = !root.ctrlHeld
            } else if (cap.action === "alt") {
              root.altHeld = !root.altHeld
            } else if (cap.action === "super") {
              root.superHeld = !root.superHeld
            } else if (cap.action === "layer_abc") {
              root.keyLayer = "abc"
            } else if (cap.action === "layer_123") {
              root.keyLayer = (root.keyLayer === "123") ? "abc" : "123"
            } else if (cap.action === "layer_fn") {
              root.keyLayer = (root.keyLayer === "fn") ? "abc" : "fn"
            } else if (cap.action === "ime") {
              root.toggleIme()
            } else if (cap.action === "hide") {
              root.runOskCmd(["hide"])
            } else if (cap.keyCode >= 0) {
              root.tapKey(cap.keyCode, cap.extraMod)
              if (cap.repeatable) {
                root.repeatKeyCode = cap.keyCode
                repeatDelayTimer.restart()
              }
            }
          }
          onReleased: {
            if (cap.repeatable) {
              repeatDelayTimer.stop()
              repeatTickTimer.stop()
              root.repeatKeyCode = -1
            }
          }
          onCanceled: {
            if (cap.repeatable) {
              repeatDelayTimer.stop()
              repeatTickTimer.stop()
              root.repeatKeyCode = -1
            }
          }
        }
      }
    }

    Rectangle {
      id: shellFrame
      anchors.fill: parent
      radius: 14
      color: Qt.rgba(0.08, 0.09, 0.12, 0.92)
      border.width: 1
      border.color: Qt.rgba(1, 1, 1, 0.18)

      Column {
        anchors.fill: parent
        anchors.margins: 8
        spacing: 6

        // ---- Top Toolbar / Drag Handle ----
        Item {
          id: topBar
          width: parent.width
          height: 30

          // Drag background (only moves window in floating mode)
          MouseArea {
            anchors.fill: parent
            cursorShape: oskWindow.isFloating ? Qt.SizeAllCursor : Qt.ArrowCursor
            onPressed: function(mouse) {
              if (!oskWindow.isFloating) return
              dragState.dragging = true
              dragState.startGlobalX = mouse.x + root.floatX
              dragState.startGlobalY = mouse.y + root.floatY
              dragState.startFloatX = root.floatX
              dragState.startFloatY = root.floatY
            }
            onPositionChanged: function(mouse) {
              if (!dragState.dragging || !oskWindow.isFloating) return
              var curX = mouse.x + root.floatX
              var curY = mouse.y + root.floatY
              var nx = dragState.startFloatX + (curX - dragState.startGlobalX)
              var ny = dragState.startFloatY + (curY - dragState.startGlobalY)
              var maxX = Math.max(8, (oskWindow.screen ? oskWindow.screen.width : 1065) - oskWindow.panelW - 8)
              var maxY = Math.max(36, (oskWindow.screen ? oskWindow.screen.height : 710) - oskWindow.panelH - 8)
              root.floatX = Math.max(8, Math.min(maxX, Math.round(nx)))
              root.floatY = Math.max(36, Math.min(maxY, Math.round(ny)))
            }
            onReleased: {
              if (!dragState.dragging) return
              dragState.dragging = false
              root.runOskCmd(["set-pos", String(root.floatX), String(root.floatY)])
            }
          }

          Row {
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            spacing: 5

            // Mode toggle pill (Floating <-> Docked)
            Rectangle {
              height: 24
              width: modeLbl.implicitWidth + 14
              radius: 6
              color: Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.22)
              border.width: 1
              border.color: Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.55)
              Text {
                id: modeLbl
                anchors.centerIn: parent
                text: oskWindow.isFloating ? "⋮⋮ 悬浮" : "▁ 停靠"
                color: "#F0F4F8"
                font.family: root.fontFamily
                font.pixelSize: 11
                font.weight: Font.Medium
              }
              MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.runOskCmd(["toggle-mode"])
              }
            }

            // Quick utility keys: Esc, Tab, 中/英
            Repeater {
              model: [
                { t: "Esc", code: 1, mod: 0, act: "" },
                { t: "Tab", code: 15, mod: 0, act: "" },
                { t: root.imeChinese ? "中" : "EN", code: 0, mod: 0, act: "ime" }
              ]
              Rectangle {
                readonly property bool isImeActive: modelData.act === "ime" && root.imeChinese
                height: 24
                width: modelData.act === "ime" ? 36 : (utilLbl.implicitWidth + 14)
                radius: 6
                color: utilMa.pressed
                  ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.78)
                  : (isImeActive
                      ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.34)
                      : Qt.rgba(1, 1, 1, 0.10))
                border.width: 1
                border.color: isImeActive
                  ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.85)
                  : Qt.rgba(1, 1, 1, 0.14)
                Text {
                  id: utilLbl
                  anchors.centerIn: parent
                  text: modelData.t
                  color: "#E8EEF5"
                  font.family: root.fontFamily
                  font.pixelSize: 11
                  font.weight: modelData.act === "ime" ? Font.DemiBold : Font.Normal
                }
                MouseArea {
                  id: utilMa
                  anchors.fill: parent
                  onPressed: {
                    if (modelData.act === "ime") root.toggleIme()
                    else root.tapKey(modelData.code, modelData.mod)
                  }
                }
              }
            }
          }

          // Right side: Arrow keys + Hide button
          Row {
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            Repeater {
              model: [
                { t: "←", code: 105 },
                { t: "↑", code: 103 },
                { t: "↓", code: 108 },
                { t: "→", code: 106 }
              ]
              Rectangle {
                height: 24
                width: 28
                radius: 6
                color: arrMa.pressed ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.7) : Qt.rgba(1, 1, 1, 0.10)
                border.width: 1
                border.color: Qt.rgba(1, 1, 1, 0.14)
                Text {
                  anchors.centerIn: parent
                  text: modelData.t
                  color: "#E8EEF5"
                  font.family: root.fontFamily
                  font.pixelSize: 12
                }
                MouseArea {
                  id: arrMa
                  anchors.fill: parent
                  onPressed: {
                    root.tapKey(modelData.code, 0)
                    root.repeatKeyCode = modelData.code
                    repeatDelayTimer.restart()
                  }
                  onReleased: {
                    repeatDelayTimer.stop()
                    repeatTickTimer.stop()
                    root.repeatKeyCode = -1
                  }
                  onCanceled: {
                    repeatDelayTimer.stop()
                    repeatTickTimer.stop()
                    root.repeatKeyCode = -1
                  }
                }
              }
            }

            Rectangle {
              height: 24
              width: 44
              radius: 6
              color: hideMa.pressed ? Qt.rgba(1, 0.35, 0.35, 0.5) : Qt.rgba(1, 1, 1, 0.12)
              border.width: 1
              border.color: Qt.rgba(1, 1, 1, 0.18)
              Text {
                anchors.centerIn: parent
                text: "收起"
                color: "#F0F4F8"
                font.family: root.fontFamily
                font.pixelSize: 11
              }
              MouseArea {
                id: hideMa
                anchors.fill: parent
                onClicked: root.runOskCmd(["hide"])
              }
            }
          }
        }

        // ---- Keyboard Matrix ----
        Column {
          id: keyArea
          width: parent.width
          height: parent.height - topBar.height - 6
          spacing: 5

          readonly property int rowCount: keyArea.activeRows.length
          readonly property int rowHeight: Math.floor((height - (rowCount - 1) * 5) / rowCount)

          readonly property var abcRows: [
            [
              { l: "1", sl: "!", c: 2 }, { l: "2", sl: "@", c: 3 }, { l: "3", sl: "#", c: 4 }, { l: "4", sl: "$", c: 5 },
              { l: "5", sl: "%", c: 6 }, { l: "6", sl: "^", c: 7 }, { l: "7", sl: "&", c: 8 }, { l: "8", sl: "*", c: 9 },
              { l: "9", sl: "(", c: 10 }, { l: "0", sl: ")", c: 11 },
              { l: "⌫", c: 14, w: 1.35, sp: true, rep: true }
            ],
            [
              { l: "q", c: 16 }, { l: "w", c: 17 }, { l: "e", c: 18 }, { l: "r", c: 19 }, { l: "t", c: 20 },
              { l: "y", c: 21 }, { l: "u", c: 22 }, { l: "i", c: 23 }, { l: "o", c: 24 }, { l: "p", c: 25 },
              { l: "-", sl: "_", c: 12, w: 0.9 }
            ],
            [
              { l: "a", c: 30, w: 1.1 }, { l: "s", c: 31 }, { l: "d", c: 32 }, { l: "f", c: 33 }, { l: "g", c: 34 },
              { l: "h", c: 35 }, { l: "j", c: 36 }, { l: "k", c: 37 }, { l: "l", c: 38 },
              { l: "↵", c: 28, w: 1.65, sp: true }
            ],
            [
              { l: root.shiftMode === 2 ? "⇪" : "⇧", act: "shift", w: 1.35, sp: true },
              { l: "z", c: 44 }, { l: "x", c: 45 }, { l: "c", c: 46 }, { l: "v", c: 47 },
              { l: "b", c: 48 }, { l: "n", c: 49 }, { l: "m", c: 50 },
              { l: ",", sl: "<", c: 51 }, { l: ".", sl: ">", c: 52 }, { l: "/", sl: "?", c: 53 }
            ],
            [
              { l: "符号", act: "layer_123", w: 1.25, sp: true },
              { l: "Ctrl", act: "ctrl", w: 1.05, sp: true },
              { l: "Alt", act: "alt", w: 1.0, sp: true },
              { l: "⌘", act: "super", w: 0.9, sp: true },
              { l: "空格", c: 57, w: 4.1, sp: false },
              { l: "=", sl: "+", c: 13, w: 0.9 },
              { l: "Fn", act: "layer_fn", w: 1.05, sp: true }
            ]
          ]

          readonly property var symRows: [
            [
              { l: "1", c: 2 }, { l: "2", c: 3 }, { l: "3", c: 4 }, { l: "4", c: 5 }, { l: "5", c: 6 },
              { l: "6", c: 7 }, { l: "7", c: 8 }, { l: "8", c: 9 }, { l: "9", c: 10 }, { l: "0", c: 11 },
              { l: "⌫", c: 14, w: 1.35, sp: true, rep: true }
            ],
            [
              { l: "!", c: 2, m: 1 }, { l: "@", c: 3, m: 1 }, { l: "#", c: 4, m: 1 }, { l: "$", c: 5, m: 1 },
              { l: "%", c: 6, m: 1 }, { l: "^", c: 7, m: 1 }, { l: "&", c: 8, m: 1 }, { l: "*", c: 9, m: 1 },
              { l: "(", c: 10, m: 1 }, { l: ")", c: 11, m: 1 }, { l: "↵", c: 28, w: 1.35, sp: true }
            ],
            [
              { l: "-", c: 12 }, { l: "_", c: 12, m: 1 }, { l: "=", c: 13 }, { l: "+", c: 13, m: 1 },
              { l: "[", c: 26 }, { l: "]", c: 27 }, { l: "{", c: 26, m: 1 }, { l: "}", c: 27, m: 1 },
              { l: "\\", c: 43 }, { l: "|", c: 43, m: 1 }, { l: "`", c: 41 }
            ],
            [
              { l: "ABC", act: "layer_abc", w: 1.3, sp: true },
              { l: ";", c: 39 }, { l: ":", c: 39, m: 1 }, { l: "'", c: 40 }, { l: "\"", c: 40, m: 1 },
              { l: "空格", c: 57, w: 2.8 },
              { l: "~", c: 41, m: 1 }, { l: "?", c: 53, m: 1 },
              { l: "Fn", act: "layer_fn", w: 1.1, sp: true }
            ]
          ]

          readonly property var fnRows: [
            [
              { l: "F1", c: 59 }, { l: "F2", c: 60 }, { l: "F3", c: 61 }, { l: "F4", c: 62 },
              { l: "F5", c: 63 }, { l: "F6", c: 64 }, { l: "F7", c: 65 }, { l: "F8", c: 66 },
              { l: "F9", c: 67 }, { l: "F10", c: 68 }, { l: "F11", c: 87 }, { l: "F12", c: 88 }
            ],
            [
              { l: "Home", c: 102, w: 1.3, sp: true }, { l: "End", c: 107, w: 1.3, sp: true },
              { l: "PgUp", c: 104, w: 1.3, sp: true }, { l: "PgDn", c: 109, w: 1.3, sp: true },
              { l: "Ins", c: 110, w: 1.2, sp: true }, { l: "Del", c: 111, w: 1.4, sp: true, rep: true },
              { l: "⌫", c: 14, w: 1.4, sp: true, rep: true }
            ],
            [
              { l: "全选", c: 30, m: 4, w: 1.3, sp: true },
              { l: "复制", c: 46, m: 4, w: 1.3, sp: true },
              { l: "粘贴", c: 47, m: 4, w: 1.3, sp: true },
              { l: "剪切", c: 45, m: 4, w: 1.3, sp: true },
              { l: "撤销", c: 44, m: 4, w: 1.3, sp: true },
              { l: "清屏", c: 38, m: 4, w: 1.3, sp: true },
              { l: "↵", c: 28, w: 1.4, sp: true }
            ],
            [
              { l: "ABC", act: "layer_abc", w: 1.4, sp: true },
              { l: "123", act: "layer_123", w: 1.4, sp: true },
              { l: "Ctrl", act: "ctrl", w: 1.2, sp: true },
              { l: "Alt", act: "alt", w: 1.2, sp: true },
              { l: "⌘", act: "super", w: 1.2, sp: true },
              { l: "空格", c: 57, w: 2.8 }
            ]
          ]

          readonly property var activeRows: root.keyLayer === "123" ? symRows : (root.keyLayer === "fn" ? fnRows : abcRows)

          Repeater {
            model: keyArea.activeRows
            Row {
              id: keyRow
              width: keyArea.width
              height: keyArea.rowHeight
              spacing: 4

              readonly property var rowKeys: modelData
              readonly property real totalWeight: {
                var s = 0
                for (var i = 0; i < rowKeys.length; i++) s += (rowKeys[i].w || 1.0)
                return s
              }
              readonly property real availW: width - Math.max(0, rowKeys.length - 1) * spacing

              Repeater {
                model: keyRow.rowKeys
                Loader {
                  sourceComponent: keyCapComp
                  width: Math.max(24, Math.floor(keyRow.availW * (modelData.w || 1.0) / keyRow.totalWeight))
                  height: keyArea.rowHeight
                  onLoaded: {
                    item.label = modelData.l || ""
                    item.shiftLabel = modelData.sl || ""
                    item.keyCode = (typeof modelData.c === "number") ? modelData.c : -1
                    item.extraMod = modelData.m || 0
                    item.special = !!modelData.sp
                    item.repeatable = !!modelData.rep
                    item.action = modelData.act || ""
                    item.activeState = Qt.binding(function() {
                      if (modelData.act === "shift") return root.shiftMode > 0
                      if (modelData.act === "ctrl") return root.ctrlHeld
                      if (modelData.act === "alt") return root.altHeld
                      if (modelData.act === "super") return root.superHeld
                      if (modelData.act === "layer_123") return root.keyLayer === "123"
                      if (modelData.act === "layer_fn") return root.keyLayer === "fn"
                      return false
                    })
                  }
                }
              }
            }
          }
        }
      }
    }
  }
}
