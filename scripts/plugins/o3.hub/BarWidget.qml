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
  moduleName: "o3.hub"

  readonly property color foreground: bar ? bar.foreground : Commons.Color.popups.text
  readonly property color dim: Qt.darker(foreground, 1.45)
  readonly property color accent: Commons.Color.accent
  readonly property color okColor: "#3DDC84"
  readonly property color miOrange: "#FF6900"
  readonly property color warnColor: "#F5A623"
  readonly property string fontFamily: bar ? bar.fontFamily : Style.font.family

  property bool opened: false
  property bool eqExpanded: false
  property bool oskExpanded: false
  property bool hyperosArmed: false

  // Unified hardware state
  property string powerProfile: "balanced"
  property int brightnessPct: 50
  property bool autoBrightness: true
  property bool kbdConnected: true
  property int kbdBacklightPct: 50
  property int socTemp: 0
  property bool camReady: false
  property bool camStreaming: false
  property string camRes: "1920x1080"

  // Dolby Atmos + EQ state
  property bool dolbyEnabled: true
  property bool levelerEnabled: false
  property real dolbyGain: 0.0
  property string dolbyPreset: "flat"
  property var dolbyBands: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
  readonly property var bandLabels: ["31", "62", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"]
  readonly property var presetList: [
    { id: "flat",   label: "原厂" },
    { id: "bass",   label: "低音" },
    { id: "vocal",  label: "人声" },
    { id: "cinema", label: "影院" },
    { id: "night",  label: "深夜" },
    { id: "rock",   label: "摇滚" }
  ]

  // Floating/Docked OSK state (embedded directly so top bar needs only 1 icon!)
  property bool oskVisible: false
  property string oskMode: "floating"
  property bool autoPopup: true
  property bool fabEnabled: true
  property int floatX: 200
  property int floatY: 380
  property string keyLayer: "abc"
  property int shiftMode: 0
  property bool ctrlHeld: false
  property bool altHeld: false
  property bool superHeld: false
  property bool imeChinese: false
  property double lastShiftTapMs: 0
  property int repeatKeyCode: -1

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  function setHubOpenFlag(isOpen) {
    hubFlagProc.command = ["sh", "-c", isOpen ? "printf 1 > /run/user/1000/o3-hub-open" : "rm -f /run/user/1000/o3-hub-open"]
    hubFlagProc.running = false
    hubFlagProc.running = true
  }

  function open() {
    if (root.bar) root.bar.activePopout = root
    root.opened = true
    setHubOpenFlag(true)
    refreshHub()
  }

  function close() {
    root.opened = false
    setHubOpenFlag(false)
    root.hyperosArmed = false
    disarmTimer.stop()
    if (root.bar && root.bar.activePopout === root) root.bar.activePopout = null
  }

  function toggle() {
    root.opened ? root.close() : root.open()
  }

  function applyHubJson(text) {
    try {
      var d = JSON.parse(String(text || "").trim())
      if (!d) return
      if (d.profile) root.powerProfile = String(d.profile)
      if (typeof d.brightness === "number") root.brightnessPct = Math.round(d.brightness)
      root.autoBrightness = !!d.auto_brightness
      root.kbdConnected = !!d.kbd_connected
      if (typeof d.kbd_backlight === "number") root.kbdBacklightPct = Math.round(d.kbd_backlight)
      if (typeof d.soc_temp === "number") root.socTemp = Math.round(d.soc_temp)
      if (d.camera) {
        root.camReady = !!d.camera.ready
        root.camStreaming = !!d.camera.streaming
        root.camRes = String(d.camera.res || "1920x1080")
      }
      if (d.dolby) {
        root.dolbyEnabled = !!d.dolby.dolby
        root.levelerEnabled = !!d.dolby.leveler
        root.dolbyGain = Number(d.dolby.gain || 0)
        root.dolbyPreset = String(d.dolby.preset || "flat")
        if (d.dolby.bands && d.dolby.bands.length === 10) {
          var b = []
          for (var i = 0; i < 10; i++) b.push(Number(d.dolby.bands[i]))
          root.dolbyBands = b
        }
      }
      if (d.osk) applyOskObj(d.osk)
    } catch (e) {}
  }

  function applyOskObj(d) {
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
  }

  function applyOskText(text) {
    try { applyOskObj(JSON.parse(String(text || "").trim())) } catch (e) {}
  }

  function refreshHub() {
    if (hubStatusProc.running) return
    hubStatusProc.buf = ""
    hubStatusProc.running = true
  }

  function runHub(args) {
    hubActProc.buf = ""
    hubActProc.command = ["/usr/local/bin/o3-hub"].concat(args)
    hubActProc.running = false
    hubActProc.running = true
  }

  function runOsk(args) {
    oskCmdProc.buf = ""
    oskCmdProc.command = ["/usr/local/bin/o3-osk"].concat(args)
    oskCmdProc.running = false
    oskCmdProc.running = true
  }

  function sendDolbySet() {
    var bstr = []
    for (var i = 0; i < 10; i++) bstr.push(Number(root.dolbyBands[i] || 0).toFixed(1))
    dolbySetProc.command = [
      "/usr/local/bin/o3-dolby", "set",
      "dolby=" + (root.dolbyEnabled ? "1" : "0"),
      "leveler=" + (root.levelerEnabled ? "1" : "0"),
      "gain=" + Number(root.dolbyGain).toFixed(1),
      "preset=" + root.dolbyPreset,
      "bands=" + bstr.join(",")
    ]
    dolbySetProc.running = false
    dolbySetProc.running = true
  }

  function applyDolbyPreset(pid) {
    var map = {
      "flat":   [0, 0, 0, 0, 0, 0, 0, 0, 0, 0],
      "bass":   [5, 4, 3, 1, 0, 0, 1, 2, 2, 1],
      "vocal":  [-2, -1, 0, 2, 4, 4, 3, 1, 0, -1],
      "cinema": [4, 3, 1, 0, 1, 2, 3, 4, 3, 2],
      "night":  [-3, -2, 0, 2, 2, 1, 0, -1, -2, -3],
      "rock":   [4, 3, 1, -1, 0, 2, 3, 4, 4, 3]
    }
    root.dolbyPreset = pid
    if (map[pid]) root.dolbyBands = map[pid].slice()
    sendDolbySet()
  }

  function sendVkbd(line) {
    if (!vkbdProc.running) vkbdProc.running = true
    try { vkbdProc.write(line + "\n") } catch (e) {}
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
    // Called on every status poll while the OSK is hidden; avoid sending a
    // duplicate RESET (virtual keyboard modifiers count as Hyprland input
    // activity and would keep the session from ever going idle).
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
    if (mod > 0) sendVkbd("CHORD " + mod + " " + code)
    else sendVkbd("TAP " + code)
    if (root.shiftMode === 1) root.shiftMode = 0
    if (root.ctrlHeld) root.ctrlHeld = false
    if (root.altHeld) root.altHeld = false
    if (root.superHeld) root.superHeld = false
  }

  function tapShift() {
    var now = Date.now()
    if (root.shiftMode === 1 && (now - root.lastShiftTapMs) < 380) root.shiftMode = 2
    else if (root.shiftMode > 0) root.shiftMode = 0
    else root.shiftMode = 1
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

  // Zero-fork persistent Wayland virtual keyboard injector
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

  // Lightweight OSK state sync (fast response to touch auto-popup & SUPER+K)
  Timer {
    id: oskPollTimer
    interval: 220
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: {
      if (!oskPollProc.running) {
        oskPollProc.buf = ""
        oskPollProc.running = true
      }
    }
  }

  // Periodic hardware status refresh (faster while Control Center is open)
  Timer {
    id: hubPollTimer
    interval: root.opened ? 2000 : 8000
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: root.refreshHub()
  }

  Timer {
    id: disarmTimer
    interval: 4000
    repeat: false
    onTriggered: root.hyperosArmed = false
  }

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

  Process {
    id: oskPollProc
    property string buf: ""
    command: ["/usr/local/bin/o3-osk", "status-json"]
    stdout: SplitParser { onRead: data => oskPollProc.buf += data }
    onExited: root.applyOskText(oskPollProc.buf)
  }

  Process {
    id: oskCmdProc
    property string buf: ""
    stdout: SplitParser { onRead: data => oskCmdProc.buf += data }
    onExited: root.applyOskText(oskCmdProc.buf)
  }

  Process {
    id: hubStatusProc
    property string buf: ""
    command: ["/usr/local/bin/o3-hub", "status"]
    stdout: SplitParser { onRead: data => hubStatusProc.buf += data }
    onExited: root.applyHubJson(hubStatusProc.buf)
  }

  Process {
    id: hubActProc
    property string buf: ""
    stdout: SplitParser { onRead: data => hubActProc.buf += data }
    onExited: root.applyHubJson(hubActProc.buf)
  }

  Process {
    id: dolbySetProc
  }

  Process {
    id: hubFlagProc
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

  Connections {
    target: root.bar
    ignoreUnknownSignals: true
    function onActivePopoutChanged() {
      if (root.opened && root.bar && root.bar.activePopout !== root) {
        root.opened = false
        root.setHubOpenFlag(false)
        root.hyperosArmed = false
      }
    }
  }

  // ---- Top Bar Icon: Crisp Native Nerd Font Sliders () via OpticalGlyph ----
  // Avoids BarIconContent shrinking custom Canvas icons down to 12px.
  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    text: "\uF1DE"
    active: root.opened || root.camStreaming
    tooltipText: "O3 控制中心 (左键展开 · 右键开关键盘)"
    onPressed: function(btn) {
      if (btn === Qt.RightButton) {
        root.runOsk(["toggle"])
      } else {
        root.toggle()
      }
    }
  }

  // =========================================================================
  // Unified Tablet Control Center Dropdown Card
  // =========================================================================
  PopupCard {
    id: card
    anchorItem: button
    bar: root.bar
    owner: root
    open: root.opened
    contentWidth: card.fittedContentWidth(Style.space(360))
    contentHeight: card.fittedContentHeight(ccCol.implicitHeight)

    Column {
      id: ccCol
      width: parent.width
      spacing: 10

      // ---- Header ----
      Row {
        width: parent.width
        spacing: 8
        Column {
          width: parent.width - tempPill.width - 8
          spacing: 1
          Text {
            text: "O3 控制中心"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: 15
            font.weight: Font.DemiBold
          }
          Text {
            text: "Xiaomi Pad 9 Pro Max · XRING O3"
            color: root.dim
            font.family: root.fontFamily
            font.pixelSize: 11
          }
        }
        Rectangle {
          id: tempPill
          height: 24
          width: tempLbl.implicitWidth + 14
          radius: 12
          anchors.verticalCenter: parent.verticalCenter
          color: Qt.rgba(1, 1, 1, 0.08)
          border.width: 1
          border.color: Qt.rgba(1, 1, 1, 0.14)
          Text {
            id: tempLbl
            anchors.centerIn: parent
            text: (root.socTemp > 0 ? (root.socTemp + "°C · ") : "") + (root.powerProfile === "performance" ? "性能" : (root.powerProfile === "power-saver" ? "省电" : "平衡"))
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: 11
          }
        }
      }

      // ---- 2x2 Quick Tiles (Phone/Tablet Control Center Grid) ----
      Grid {
        width: parent.width
        columns: 2
        rowSpacing: 8
        columnSpacing: 8

        readonly property int tileW: Math.floor((width - 8) / 2)
        readonly property int tileH: 58

        // Tile 1: Floating Touch Keyboard
        Rectangle {
          width: parent.tileW
          height: parent.tileH
          radius: 12
          color: root.oskVisible ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.24) : Qt.rgba(1, 1, 1, 0.06)
          border.width: 1
          border.color: root.oskVisible ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)

          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
              root.close()
              root.runOsk(["toggle"])
            }
          }

          Column {
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.right: oskMoreBtn.left
            anchors.rightMargin: 4
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Text {
              text: "触控键盘"
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: 13
              font.weight: Font.Medium
            }
            Text {
              text: (root.oskMode === "floating" ? "悬浮" : "停靠") + " · " + (root.autoPopup ? "自动弹起" : "手动")
              color: root.oskVisible ? root.okColor : root.dim
              font.family: root.fontFamily
              font.pixelSize: 10
              elide: Text.ElideRight
              width: parent.width
            }
          }

          Rectangle {
            id: oskMoreBtn
            anchors.right: parent.right
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            width: 26
            height: 26
            radius: 13
            color: root.oskExpanded ? Qt.rgba(1, 1, 1, 0.20) : Qt.rgba(1, 1, 1, 0.08)
            Text {
              anchors.centerIn: parent
              text: root.oskExpanded ? "▴" : "▾"
              color: root.foreground
              font.pixelSize: 11
            }
            MouseArea {
              anchors.fill: parent
              cursorShape: Qt.PointingHandCursor
              onClicked: {
                root.oskExpanded = !root.oskExpanded
                if (root.oskExpanded) root.eqExpanded = false
              }
            }
          }
        }

        // Tile 2: Dolby Atmos + Expandable EQ
        Rectangle {
          width: parent.tileW
          height: parent.tileH
          radius: 12
          color: root.dolbyEnabled ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.24) : Qt.rgba(1, 1, 1, 0.06)
          border.width: 1
          border.color: root.dolbyEnabled ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)

          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
              root.dolbyEnabled = !root.dolbyEnabled
              root.sendDolbySet()
            }
          }

          Column {
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.right: eqMoreBtn.left
            anchors.rightMargin: 4
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Text {
              text: "杜比全景声"
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: 13
              font.weight: Font.Medium
            }
            Text {
              text: root.dolbyEnabled ? ("已开启 · " + root.dolbyPreset) : "已关闭"
              color: root.dolbyEnabled ? root.okColor : root.dim
              font.family: root.fontFamily
              font.pixelSize: 10
              elide: Text.ElideRight
              width: parent.width
            }
          }

          Rectangle {
            id: eqMoreBtn
            anchors.right: parent.right
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            width: 34
            height: 24
            radius: 12
            color: root.eqExpanded ? Qt.rgba(1, 1, 1, 0.22) : Qt.rgba(1, 1, 1, 0.09)
            Text {
              anchors.centerIn: parent
              text: root.eqExpanded ? "EQ▴" : "EQ▾"
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: 10
            }
            MouseArea {
              anchors.fill: parent
              cursorShape: Qt.PointingHandCursor
              onClicked: {
                root.eqExpanded = !root.eqExpanded
                if (root.eqExpanded) root.oskExpanded = false
              }
            }
          }
        }

        // Tile 3: Front Camera Status / Restart
        Rectangle {
          width: parent.tileW
          height: parent.tileH
          radius: 12
          color: root.camStreaming
            ? Qt.rgba(0.24, 0.86, 0.52, 0.22)
            : (root.camReady ? Qt.rgba(1, 1, 1, 0.08) : Qt.rgba(1, 0.36, 0.36, 0.14))
          border.width: 1
          border.color: root.camStreaming
            ? Qt.rgba(0.24, 0.86, 0.52, 0.65)
            : Qt.rgba(1, 1, 1, 0.12)

          Column {
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Text {
              text: "前置摄像头"
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: 13
              font.weight: Font.Medium
            }
            Text {
              text: root.camStreaming ? ("使用中 · " + root.camRes) : (root.camReady ? ("就绪 · 点击重启节点") : "未就绪 · 点击修复")
              color: root.camStreaming ? root.okColor : root.dim
              font.family: root.fontFamily
              font.pixelSize: 10
              elide: Text.ElideRight
              width: parent.width
            }
          }

          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: root.runHub(["restart-camera"])
          }
        }

        // Tile 4: Auto-Brightness Toggle
        Rectangle {
          width: parent.tileW
          height: parent.tileH
          radius: 12
          color: root.autoBrightness ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.24) : Qt.rgba(1, 1, 1, 0.06)
          border.width: 1
          border.color: root.autoBrightness ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)

          Column {
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Text {
              text: "自动亮度"
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: 13
              font.weight: Font.Medium
            }
            Text {
              text: root.autoBrightness ? "光感跟随已开启" : "手动调节模式"
              color: root.autoBrightness ? root.okColor : root.dim
              font.family: root.fontFamily
              font.pixelSize: 10
              elide: Text.ElideRight
              width: parent.width
            }
          }

          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: root.runHub(["toggle-auto-brightness"])
          }
        }
      }

      // ---- Inline Expandable Panel A: Touch Keyboard Options ----
      Rectangle {
        visible: root.oskExpanded
        width: parent.width
        height: oskSubCol.implicitHeight + 16
        radius: 10
        color: Qt.rgba(1, 1, 1, 0.05)
        border.width: 1
        border.color: Qt.rgba(1, 1, 1, 0.10)

        Column {
          id: oskSubCol
          anchors.left: parent.left
          anchors.right: parent.right
          anchors.top: parent.top
          anchors.margins: 8
          spacing: 6

          Row {
            width: parent.width
            spacing: 6
            Repeater {
              model: [
                { id: "floating", label: "悬浮拖拽键盘" },
                { id: "docked",   label: "底部停靠键盘" }
              ]
              Rectangle {
                readonly property bool sel: root.oskMode === modelData.id
                width: Math.floor((oskSubCol.width - 6) / 2)
                height: 28
                radius: 7
                color: sel ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.25) : Qt.rgba(1, 1, 1, 0.06)
                border.width: 1
                border.color: sel ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)
                Text {
                  anchors.centerIn: parent
                  text: modelData.label
                  color: root.foreground
                  font.family: root.fontFamily
                  font.pixelSize: 11
                }
                MouseArea {
                  anchors.fill: parent
                  cursorShape: Qt.PointingHandCursor
                  onClicked: root.runOsk(["mode", modelData.id])
                }
              }
            }
          }

          Row {
            width: parent.width
            spacing: 6
            Rectangle {
              width: Math.floor((oskSubCol.width - 6) / 2)
              height: 28
              radius: 7
              color: root.autoPopup ? Qt.rgba(0.24, 0.86, 0.52, 0.16) : Qt.rgba(1, 1, 1, 0.06)
              border.width: 1
              border.color: root.autoPopup ? Qt.rgba(0.24, 0.86, 0.52, 0.50) : Qt.rgba(1, 1, 1, 0.10)
              Text {
                anchors.centerIn: parent
                text: "触摸自动弹出: " + (root.autoPopup ? "开" : "关")
                color: root.autoPopup ? root.okColor : root.dim
                font.family: root.fontFamily
                font.pixelSize: 11
              }
              MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.runOsk(["toggle-auto"])
              }
            }
            Rectangle {
              width: Math.floor((oskSubCol.width - 6) / 2)
              height: 28
              radius: 7
              color: root.fabEnabled ? Qt.rgba(0.24, 0.86, 0.52, 0.16) : Qt.rgba(1, 1, 1, 0.06)
              border.width: 1
              border.color: root.fabEnabled ? Qt.rgba(0.24, 0.86, 0.52, 0.50) : Qt.rgba(1, 1, 1, 0.10)
              Text {
                anchors.centerIn: parent
                text: "右下角悬浮球: " + (root.fabEnabled ? "开" : "关")
                color: root.fabEnabled ? root.okColor : root.dim
                font.family: root.fontFamily
                font.pixelSize: 11
              }
              MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.runOsk(["toggle-fab"])
              }
            }
          }
        }
      }

      // ---- Inline Expandable Panel B: Dolby Atmos Presets & 10-Band EQ ----
      Rectangle {
        visible: root.eqExpanded
        width: parent.width
        height: eqSubCol.implicitHeight + 16
        radius: 10
        color: Qt.rgba(1, 1, 1, 0.05)
        border.width: 1
        border.color: Qt.rgba(1, 1, 1, 0.10)

        Column {
          id: eqSubCol
          anchors.left: parent.left
          anchors.right: parent.right
          anchors.top: parent.top
          anchors.margins: 8
          spacing: 8

          Row {
            width: parent.width
            spacing: 4
            Repeater {
              model: root.presetList
              Rectangle {
                readonly property bool sel: root.dolbyPreset === modelData.id
                width: Math.floor((eqSubCol.width - 20) / 6)
                height: 24
                radius: 6
                color: sel ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.28) : Qt.rgba(1, 1, 1, 0.06)
                border.width: 1
                border.color: sel ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)
                Text {
                  anchors.centerIn: parent
                  text: modelData.label
                  color: root.foreground
                  font.family: root.fontFamily
                  font.pixelSize: 10
                }
                MouseArea {
                  anchors.fill: parent
                  cursorShape: Qt.PointingHandCursor
                  onClicked: root.applyDolbyPreset(modelData.id)
                }
              }
            }
          }

          // 10-band vertical equalizer bars
          Row {
            width: parent.width
            height: 76
            spacing: 4
            Repeater {
              model: 10
              Item {
                width: Math.floor((eqSubCol.width - 36) / 10)
                height: 76
                readonly property real db: Number(root.dolbyBands[index] || 0)

                Rectangle {
                  id: track
                  anchors.horizontalCenter: parent.horizontalCenter
                  anchors.top: parent.top
                  width: 8
                  height: 58
                  radius: 4
                  color: Qt.rgba(1, 1, 1, 0.10)

                  Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: Math.max(4, Math.round(parent.height * ((db + 12.0) / 24.0)))
                    radius: 4
                    color: root.accent
                  }

                  MouseArea {
                    anchors.fill: parent
                    anchors.margins: -6
                    cursorShape: Qt.PointingHandCursor
                    function setFromY(py) {
                      var frac = 1.0 - Math.max(0.0, Math.min(1.0, py / track.height))
                      var val = Math.round((frac * 24.0 - 12.0) * 2) / 2
                      var arr = root.dolbyBands.slice()
                      arr[index] = val
                      root.dolbyBands = arr
                      root.dolbyPreset = "custom"
                    }
                    onPressed: function(m) { setFromY(m.y) }
                    onPositionChanged: function(m) { if (pressed) setFromY(m.y) }
                    onReleased: root.sendDolbySet()
                  }
                }

                Text {
                  anchors.horizontalCenter: parent.horizontalCenter
                  anchors.bottom: parent.bottom
                  text: root.bandLabels[index]
                  color: root.dim
                  font.family: root.fontFamily
                  font.pixelSize: 9
                }
              }
            }
          }
        }
      }

      // ---- Full-Width Brightness Slider (Phone Control Center Pill Style) ----
      Rectangle {
        width: parent.width
        height: 36
        radius: 10
        color: Qt.rgba(1, 1, 1, 0.07)
        border.width: 1
        border.color: Qt.rgba(1, 1, 1, 0.10)
        clip: true

        Rectangle {
          anchors.left: parent.left
          anchors.top: parent.top
          anchors.bottom: parent.bottom
          width: Math.max(36, Math.round(parent.width * root.brightnessPct / 100))
          radius: 10
          color: Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.34)
        }

        Row {
          anchors.fill: parent
          anchors.leftMargin: 12
          anchors.rightMargin: 12
          Text {
            anchors.verticalCenter: parent.verticalCenter
            text: "☀ 屏幕亮度"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: 12
            width: parent.width - blVal.width
          }
          Text {
            id: blVal
            anchors.verticalCenter: parent.verticalCenter
            text: root.brightnessPct + "%"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: 12
            font.weight: Font.Medium
          }
        }

        MouseArea {
          anchors.fill: parent
          cursorShape: Qt.PointingHandCursor
          function applyX(px) {
            var p = Math.max(2, Math.min(100, Math.round(px * 100 / width)))
            root.brightnessPct = p
          }
          onPressed: function(m) { applyX(m.x) }
          onPositionChanged: function(m) { if (pressed) applyX(m.x) }
          onReleased: root.runHub(["set-brightness", String(root.brightnessPct)])
        }
      }

      // ---- Full-Width Keyboard Backlight Slider ----
      Rectangle {
        visible: root.kbdConnected
        width: parent.width
        height: 34
        radius: 10
        color: Qt.rgba(1, 1, 1, 0.07)
        border.width: 1
        border.color: Qt.rgba(1, 1, 1, 0.10)
        clip: true

        Rectangle {
          anchors.left: parent.left
          anchors.top: parent.top
          anchors.bottom: parent.bottom
          width: root.kbdBacklightPct > 0 ? Math.max(24, Math.round(parent.width * root.kbdBacklightPct / 100)) : 0
          radius: 10
          color: Qt.rgba(1, 1, 1, 0.18)
        }

        Row {
          anchors.fill: parent
          anchors.leftMargin: 12
          anchors.rightMargin: 12
          Text {
            anchors.verticalCenter: parent.verticalCenter
            text: "⌨ 磁吸键盘背光"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: 12
            width: parent.width - kblVal.width
          }
          Text {
            id: kblVal
            anchors.verticalCenter: parent.verticalCenter
            text: root.kbdBacklightPct + "%"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: 12
            font.weight: Font.Medium
          }
        }

        MouseArea {
          anchors.fill: parent
          cursorShape: Qt.PointingHandCursor
          function applyX(px) {
            var p = Math.max(0, Math.min(100, Math.round(px * 100 / width / 10) * 10))
            root.kbdBacklightPct = p
          }
          onPressed: function(m) { applyX(m.x) }
          onPositionChanged: function(m) { if (pressed) applyX(m.x) }
          onReleased: root.runHub(["set-kbd-backlight", String(root.kbdBacklightPct)])
        }
      }

      // ---- 3-Segment Power Profile Switcher ----
      Row {
        width: parent.width
        spacing: 6
        Repeater {
          model: [
            { id: "power-saver", label: "省电模式" },
            { id: "balanced",    label: "平衡模式" },
            { id: "performance", label: "性能模式" }
          ]
          Rectangle {
            readonly property bool sel: root.powerProfile === modelData.id
            width: Math.floor((ccCol.width - 12) / 3)
            height: 30
            radius: 8
            color: sel ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.28) : Qt.rgba(1, 1, 1, 0.06)
            border.width: 1
            border.color: sel ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)
            Text {
              anchors.centerIn: parent
              text: modelData.label
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: 11
              font.weight: sel ? Font.Medium : Font.Normal
            }
            MouseArea {
              anchors.fill: parent
              cursorShape: Qt.PointingHandCursor
              onClicked: root.runHub(["set-profile", modelData.id])
            }
          }
        }
      }

      // ---- Bottom Action Row: Screen Lock + Switch to HyperOS ----
      Row {
        width: parent.width
        spacing: 8

        Rectangle {
          width: Math.floor((ccCol.width - 8) * 0.42)
          height: 36
          radius: 10
          color: lockMa.pressed ? Qt.rgba(1, 1, 1, 0.20) : Qt.rgba(1, 1, 1, 0.08)
          border.width: 1
          border.color: Qt.rgba(1, 1, 1, 0.14)
          Text {
            anchors.centerIn: parent
            text: "息屏锁屏"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: 12
            font.weight: Font.Medium
          }
          MouseArea {
            id: lockMa
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
              root.close()
              root.runHub(["screen-off"])
            }
          }
        }

        Rectangle {
          width: ccCol.width - Math.floor((ccCol.width - 8) * 0.42) - 8
          height: 36
          radius: 10
          color: root.hyperosArmed ? Qt.rgba(1.0, 0.52, 0.20, 0.92) : Qt.rgba(1.0, 0.41, 0.0, 0.24)
          border.width: 1
          border.color: root.hyperosArmed ? "#FF8533" : Qt.rgba(1.0, 0.41, 0.0, 0.65)

          Row {
            anchors.centerIn: parent
            spacing: 7
            Rectangle {
              width: 18
              height: 18
              radius: 5
              color: "#FF6900"
              anchors.verticalCenter: parent.verticalCenter
              Text {
                anchors.centerIn: parent
                text: "mi"
                color: "#FFFFFF"
                font.family: root.fontFamily
                font.pixelSize: 10
                font.weight: Font.Bold
              }
            }
            Text {
              anchors.verticalCenter: parent.verticalCenter
              text: root.hyperosArmed ? "再点一次确认切回" : "切回 HyperOS"
              color: root.hyperosArmed ? "#FFFFFF" : root.foreground
              font.family: root.fontFamily
              font.pixelSize: 12
              font.weight: Font.DemiBold
            }
          }

          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
              if (!root.hyperosArmed) {
                root.hyperosArmed = true
                disarmTimer.restart()
              } else {
                disarmTimer.stop()
                root.hyperosArmed = false
                root.close()
                root.runHub(["exit-android"])
              }
            }
          }
        }
      }
    }
  }

  // =========================================================================
  // Embedded Floating Quick-Summon Pill (bottom-right, never steals focus)
  // =========================================================================
  PanelWindow {
    id: fabWindow
    visible: false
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
        onClicked: root.runOsk(["show"])
      }
    }
  }

  // =========================================================================
  // Embedded Dual-Mode Virtual Keyboard Overlay (Floating / Docked)
  // =========================================================================
  PanelWindow {
    id: oskWindow
    visible: false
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

    Component {
      id: keyCapComp
      Rectangle {
        id: cap
        property string label: ""
        property string shiftLabel: ""
        property int keyCode: -1
        property int extraMod: 0
        property bool activeState: false
        property bool special: false
        property bool repeatable: false
        property string action: ""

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
            if (cap.action === "shift") root.tapShift()
            else if (cap.action === "ctrl") root.ctrlHeld = !root.ctrlHeld
            else if (cap.action === "alt") root.altHeld = !root.altHeld
            else if (cap.action === "super") root.superHeld = !root.superHeld
            else if (cap.action === "layer_abc") root.keyLayer = "abc"
            else if (cap.action === "layer_123") root.keyLayer = (root.keyLayer === "123") ? "abc" : "123"
            else if (cap.action === "layer_fn") root.keyLayer = (root.keyLayer === "fn") ? "abc" : "fn"
            else if (cap.action === "ime") root.toggleIme()
            else if (cap.action === "hide") root.runOsk(["hide"])
            else if (cap.keyCode >= 0) {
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
      anchors.fill: parent
      radius: 14
      color: Qt.rgba(0.08, 0.09, 0.12, 0.92)
      border.width: 1
      border.color: Qt.rgba(1, 1, 1, 0.18)

      Column {
        anchors.fill: parent
        anchors.margins: 8
        spacing: 6

        Item {
          id: topBar
          width: parent.width
          height: 30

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
              root.runOsk(["set-pos", String(root.floatX), String(root.floatY)])
            }
          }

          Row {
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            spacing: 5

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
                onClicked: root.runOsk(["toggle-mode"])
              }
            }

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

            // Quick Chinese candidate page prev/next buttons (visible in 中文 mode)
            Repeater {
              model: root.imeChinese ? [
                { t: "‹ 翻页", code: 12 },
                { t: "翻页 ›", code: 13 }
              ] : []
              Rectangle {
                height: 24
                width: pgLbl.implicitWidth + 12
                radius: 6
                color: pgMa.pressed ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.78) : Qt.rgba(1, 1, 1, 0.10)
                border.width: 1
                border.color: Qt.rgba(1, 1, 1, 0.14)
                Text {
                  id: pgLbl
                  anchors.centerIn: parent
                  text: modelData.t
                  color: "#E8EEF5"
                  font.family: root.fontFamily
                  font.pixelSize: 11
                }
                MouseArea {
                  id: pgMa
                  anchors.fill: parent
                  onPressed: root.tapKey(modelData.code, 0)
                }
              }
            }
          }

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
                onClicked: root.runOsk(["hide"])
              }
            }
          }
        }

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
