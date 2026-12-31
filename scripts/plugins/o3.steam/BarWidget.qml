import QtQuick
import QtQuick.Controls
import Quickshell
import Quickshell.Io
import qs.Commons
import qs.Commons as Commons
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.steam"

  readonly property color foreground: bar ? bar.foreground : Commons.Color.popups.text
  readonly property color dim: Qt.darker(foreground, 1.45)
  readonly property color accent: Commons.Color.accent
  readonly property color okColor: "#3DDC84"
  readonly property color storeColor: "#66C0F4"
  readonly property color warnColor: "#F5A623"
  readonly property color errColor: "#FF5C5C"
  readonly property string fontFamily: bar ? bar.fontFamily : Style.font.family

  property bool opened: false
  property bool running: false
  property bool busy: false
  property string mode: "idle"
  property string activeAppId: ""
  property string activeName: ""
  property var games: []
  property string engine: "linux"
  property bool hudEnabled: true
  property bool framegenEnabled: true
  property bool autoBorderless: false
  property string toastMsg: ""

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  function open() {
    if (root.bar) root.bar.activePopout = root
    root.opened = true
    refreshStatus()
  }

  function close() {
    root.opened = false
    if (root.bar && root.bar.activePopout === root) root.bar.activePopout = null
  }

  function toggle() {
    root.opened ? root.close() : root.open()
  }

  function showToast(msg) {
    root.toastMsg = msg
    toastTimer.restart()
  }

  function applyStatus(text) {
    try {
      var d = JSON.parse(String(text || "").trim())
      if (!d) return
      root.running = !!d.running
      root.mode = String(d.mode || "idle")
      root.activeAppId = String(d.active_appid || "")
      root.activeName = String(d.active_name || "")
      if (Array.isArray(d.games)) root.games = d.games
      if (d.settings) {
        root.engine = String(d.settings.engine || "linux")
        root.hudEnabled = d.settings.hud !== false
        root.framegenEnabled = d.settings.framegen !== false
        root.autoBorderless = d.settings.auto_borderless === true
      }
    } catch (e) {}
  }

  function refreshStatus() {
    if (statusProc.running) return
    statusProc.buf = ""
    statusProc.running = true
  }

  function runAction(args, msg, closeAfter) {
    if (root.busy) return
    root.busy = true
    actionProc.buf = ""
    actionProc.doneMsg = msg || ""
    actionProc.command = ["/usr/local/bin/o3-steam"].concat(args)
    actionProc.running = false
    actionProc.running = true
    if (closeAfter) root.close()
  }

  Timer {
    id: pollTimer
    interval: root.opened || root.running ? 2000 : 6000
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: root.refreshStatus()
  }

  Timer {
    id: toastTimer
    interval: 2200
    repeat: false
    onTriggered: root.toastMsg = ""
  }

  Process {
    id: statusProc
    property string buf: ""
    command: ["/usr/local/bin/o3-steam", "status-json"]
    stdout: SplitParser { onRead: data => statusProc.buf += data }
    onExited: root.applyStatus(statusProc.buf)
  }

  Process {
    id: actionProc
    property string buf: ""
    property string doneMsg: ""
    stdout: SplitParser { onRead: data => actionProc.buf += data + "\n" }
    stderr: SplitParser { onRead: data => actionProc.buf += data + "\n" }
    onExited: {
      root.busy = false
      if (actionProc.doneMsg.length > 0) root.showToast(actionProc.doneMsg)
      root.refreshStatus()
    }
  }

  Connections {
    target: root.bar
    ignoreUnknownSignals: true
    function onActivePopoutChanged() {
      if (root.opened && root.bar && root.bar.activePopout !== root) {
        root.opened = false
      }
    }
  }

  Component {
    id: gameIconComponent
    Item {
      width: 24
      height: 24
      Canvas {
        anchors.fill: parent
        antialiasing: true
        readonly property color fgColor: root.busy
          ? root.warnColor
          : (root.running
              ? (root.mode === "game" ? root.okColor : root.storeColor)
              : ((button.active && button.useActiveColor) ? button.foreground : root.dim))
        onFgColorChanged: requestPaint()
        Component.onCompleted: requestPaint()
        onPaint: {
          var ctx = getContext("2d")
          ctx.clearRect(0, 0, width, height)
          var c = String(fgColor)
          ctx.strokeStyle = c
          ctx.fillStyle = c
          ctx.lineWidth = 1.6
          ctx.lineJoin = "round"
          ctx.lineCap = "round"
          // Minimal crisp gamepad silhouette
          ctx.beginPath()
          ctx.moveTo(6.5, 8.2)
          ctx.lineTo(17.5, 8.2)
          ctx.quadraticCurveTo(20.6, 8.4, 21.0, 12.6)
          ctx.quadraticCurveTo(21.2, 16.6, 18.6, 17.2)
          ctx.quadraticCurveTo(16.8, 17.5, 15.2, 14.8)
          ctx.lineTo(8.8, 14.8)
          ctx.quadraticCurveTo(7.2, 17.5, 5.4, 17.2)
          ctx.quadraticCurveTo(2.8, 16.6, 3.0, 12.6)
          ctx.quadraticCurveTo(3.4, 8.4, 6.5, 8.2)
          ctx.closePath()
          ctx.stroke()
          // Left D-pad cross
          ctx.beginPath()
          ctx.moveTo(7.5, 10.4); ctx.lineTo(7.5, 13.2)
          ctx.moveTo(6.1, 11.8); ctx.lineTo(8.9, 11.8)
          ctx.stroke()
          // Right AB dots
          ctx.beginPath(); ctx.arc(16.6, 10.9, 1.0, 0, Math.PI * 2); ctx.fill()
          ctx.beginPath(); ctx.arc(15.0, 12.6, 1.0, 0, Math.PI * 2); ctx.fill()
        }
      }
    }
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    iconComponent: gameIconComponent
    labelText: root.running ? (root.mode === "game" ? "GAME" : "STM") : ""
    active: root.opened || root.running
    tooltipText: root.running
      ? ((root.mode === "game" ? ("游戏中: " + (root.activeName || root.activeAppId)) : "Steam 商店 / 下载管理运行中")
         + "\n左键: 打开游戏面板 · 右键: 立即结束游戏/Steam")
      : "Steam 游戏快捷启动 (PanVK 120Hz)\n左键: 一键启动已装游戏或打开 Steam 商店"
    onPressed: function(btn) {
      if (btn === Qt.RightButton) {
        if (root.running) root.runAction(["stop"], "已结束 Steam / 游戏", false)
      } else {
        root.toggle()
      }
    }
  }

  PopupCard {
    id: card
    anchorItem: button
    bar: root.bar
    owner: root
    open: root.opened
    contentWidth: card.fittedContentWidth(Style.space(352))
    contentHeight: card.fittedContentHeight(contentColumn.implicitHeight)

    Column {
      id: contentColumn
      width: parent.width
      spacing: Style.space(10)

      // Header
      Row {
        width: parent.width
        spacing: Style.space(8)
        Column {
          width: parent.width - stopBtn.width - Style.space(8)
          spacing: Style.space(2)
          Text {
            text: "Steam 游戏 (PanVK Preview 4)"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size + 1)
            font.weight: Font.DemiBold
          }
          Text {
            text: root.running
              ? (root.mode === "game"
                  ? ("游戏中 · " + (root.activeName || ("App " + root.activeAppId)) + " (Wayland 零拷贝)")
                  : "Steam 商店 / 下载管理运行中")
              : ("已安装 " + root.games.length + " 款游戏 · 点击即玩 (免命令行)")
            color: root.running ? (root.mode === "game" ? root.okColor : root.storeColor) : root.dim
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 2)
            elide: Text.ElideRight
            width: parent.width
          }
        }
        Rectangle {
          id: stopBtn
          visible: root.running
          width: stopLbl.implicitWidth + Style.space(16)
          height: Style.space(26)
          radius: Style.space(6)
          color: stopArea.containsMouse ? Qt.rgba(1, 0.36, 0.36, 0.30) : Qt.rgba(1, 0.36, 0.36, 0.16)
          border.width: 1
          border.color: Qt.rgba(1, 0.36, 0.36, 0.55)
          anchors.verticalCenter: parent.verticalCenter
          Text {
            id: stopLbl
            anchors.centerIn: parent
            text: "结束"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 2)
          }
          MouseArea {
            id: stopArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.runAction(["stop"], "已结束游戏 / Steam", false)
          }
        }
      }

      // Engine switcher: Valve Native ARM64 Linux Steam vs Wine Hangover fallback
      Row {
        width: parent.width
        spacing: Style.space(8)
        Repeater {
          model: [
            { id: "linux",    label: "Linux 原生 Steam" },
            { id: "hangover", label: "Wine 兼容备用" }
          ]
          Rectangle {
            readonly property bool selected: root.engine === modelData.id
            width: (contentColumn.width - Style.space(8)) / 2
            height: Style.space(28)
            radius: Style.space(7)
            color: selected ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.24) : Qt.rgba(1, 1, 1, 0.06)
            border.width: 1
            border.color: selected ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)
            Text {
              anchors.centerIn: parent
              text: modelData.label
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: Math.round(Style.font.size - 2)
              font.weight: selected ? Font.Medium : Font.Normal
            }
            MouseArea {
              anchors.fill: parent
              cursorShape: Qt.PointingHandCursor
              onClicked: root.runAction(["set-engine", modelData.id], "已切换: " + modelData.label, false)
            }
          }
        }
      }

      // Open Steam Store / Downloads button
      Rectangle {
        width: contentColumn.width
        height: Style.space(36)
        radius: Style.space(8)
        color: storeArea.containsMouse ? Qt.rgba(0.40, 0.75, 0.96, 0.24) : Qt.rgba(0.40, 0.75, 0.96, 0.13)
        border.width: 1
        border.color: Qt.rgba(0.40, 0.75, 0.96, 0.48)
        Row {
          anchors.fill: parent
          anchors.leftMargin: Style.space(10)
          anchors.rightMargin: Style.space(10)
          spacing: Style.space(8)
          Text {
            anchors.verticalCenter: parent.verticalCenter
            text: root.engine === "linux" ? "打开 Steam (Linux ARM64 原生)" : "打开 Steam (Wine 兼容备用)"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 1)
            font.weight: Font.Medium
            width: parent.width - storeHint.width - Style.space(8)
          }
          Text {
            id: storeHint
            anchors.verticalCenter: parent.verticalCenter
            text: root.engine === "linux" ? "Proton ARM64" : "Hangover 11"
            color: root.storeColor
            font.family: root.fontFamily
            font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
          }
        }
        MouseArea {
          id: storeArea
          anchors.fill: parent
          hoverEnabled: true
          cursorShape: Qt.PointingHandCursor
          onClicked: root.runAction(["store"], "正在打开 Steam...", true)
        }
      }

      // Installed Games list (auto-discovered from steamapps)
      Column {
        width: parent.width
        spacing: Style.space(6)

        Text {
          visible: root.games.length === 0
          text: "暂未检测到已安装游戏，请先在 Steam 商店中下载"
          color: root.dim
          font.family: root.fontFamily
          font.pixelSize: Math.round(Style.font.size - 2)
          wrapMode: Text.Wrap
          width: parent.width
        }

        Repeater {
          model: root.games
          Rectangle {
            id: gameCard
            readonly property bool isThisGame: root.running && root.mode === "game" && root.activeAppId === modelData.appid
            width: contentColumn.width
            height: Style.space(44)
            radius: Style.space(8)
            color: isThisGame
              ? Qt.rgba(0.24, 0.86, 0.52, 0.16)
              : (gameArea.containsMouse ? Qt.rgba(1, 1, 1, 0.12) : Qt.rgba(1, 1, 1, 0.05))
            border.width: 1
            border.color: isThisGame
              ? Qt.rgba(0.24, 0.86, 0.52, 0.60)
              : (gameArea.containsMouse ? Qt.rgba(1, 1, 1, 0.22) : Qt.rgba(1, 1, 1, 0.08))

            Row {
              anchors.fill: parent
              anchors.leftMargin: Style.space(10)
              anchors.rightMargin: Style.space(10)
              spacing: Style.space(8)

              Rectangle {
                width: Style.space(7)
                height: Style.space(7)
                radius: width / 2
                anchors.verticalCenter: parent.verticalCenter
                color: gameCard.isThisGame ? root.okColor : root.accent
              }

              Column {
                width: parent.width - Style.space(7) - playBadge.width - Style.space(16)
                anchors.verticalCenter: parent.verticalCenter
                spacing: Style.space(1)
                Text {
                  text: modelData.name
                  color: root.foreground
                  font.family: root.fontFamily
                  font.pixelSize: Math.round(Style.font.size - 1)
                  font.weight: gameCard.isThisGame ? Font.DemiBold : Font.Medium
                  elide: Text.ElideRight
                  width: parent.width
                }
                Text {
                  text: "AppID " + modelData.appid + (modelData.size_gb > 0 ? (" · " + modelData.size_gb + " GB") : "") + " · 原生 Wayland"
                  color: root.dim
                  font.family: root.fontFamily
                  font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
                  elide: Text.ElideRight
                  width: parent.width
                }
              }

              Rectangle {
                id: playBadge
                width: playLbl.implicitWidth + Style.space(12)
                height: Style.space(22)
                radius: Style.space(5)
                anchors.verticalCenter: parent.verticalCenter
                color: gameCard.isThisGame ? Qt.rgba(0.24, 0.86, 0.52, 0.25) : Qt.rgba(1, 1, 1, 0.09)
                Text {
                  id: playLbl
                  anchors.centerIn: parent
                  text: gameCard.isThisGame ? "运行中" : "启动"
                  color: gameCard.isThisGame ? root.okColor : root.foreground
                  font.family: root.fontFamily
                  font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
                  font.weight: Font.Medium
                }
              }
            }

            MouseArea {
              id: gameArea
              anchors.fill: parent
              hoverEnabled: true
              cursorShape: Qt.PointingHandCursor
              onClicked: root.runAction(["play", String(modelData.appid)], "正在启动 " + modelData.name + "...", true)
            }
          }
        }
      }

      // Quick toggles row: PanVK 2x FrameGen + Native FPS HUD
      Row {
        width: parent.width
        spacing: Style.space(8)
        Rectangle {
          width: (contentColumn.width - Style.space(8)) / 2
          height: Style.space(28)
          radius: Style.space(6)
          color: root.framegenEnabled ? Qt.rgba(0.24, 0.86, 0.52, 0.16) : Qt.rgba(1, 1, 1, 0.05)
          border.width: 1
          border.color: root.framegenEnabled ? Qt.rgba(0.24, 0.86, 0.52, 0.50) : Qt.rgba(1, 1, 1, 0.10)
          Text {
            anchors.centerIn: parent
            text: "2× 补帧: " + (root.framegenEnabled ? "开" : "关")
            color: root.framegenEnabled ? root.okColor : root.dim
            font.family: root.fontFamily
            font.pixelSize: Math.max(10, Math.round(Style.font.size - 3))
          }
          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: root.runAction(["toggle-framegen"], "已切换 2× 补帧 (重启游戏生效)", false)
          }
        }
        Rectangle {
          width: (contentColumn.width - Style.space(8)) / 2
          height: Style.space(28)
          radius: Style.space(6)
          color: root.hudEnabled ? Qt.rgba(0.24, 0.86, 0.52, 0.16) : Qt.rgba(1, 1, 1, 0.05)
          border.width: 1
          border.color: root.hudEnabled ? Qt.rgba(0.24, 0.86, 0.52, 0.50) : Qt.rgba(1, 1, 1, 0.10)
          Text {
            anchors.centerIn: parent
            text: "性能浮层: " + (root.hudEnabled ? "开" : "关")
            color: root.hudEnabled ? root.okColor : root.dim
            font.family: root.fontFamily
            font.pixelSize: Math.max(10, Math.round(Style.font.size - 3))
          }
          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: root.runAction(["toggle-hud"], "已切换性能浮层 (重启游戏生效)", false)
          }
        }
      }

      // Footer: Sync desktop icons + toast
      Row {
        width: parent.width
        spacing: Style.space(6)
        Text {
          width: parent.width - syncBtn.width - Style.space(6)
          anchors.verticalCenter: parent.verticalCenter
          text: root.toastMsg.length > 0 ? root.toastMsg : "新装游戏后点右侧同步桌面图标"
          color: root.toastMsg.length > 0 ? root.okColor : root.dim
          font.family: root.fontFamily
          font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
          elide: Text.ElideRight
        }
        Rectangle {
          id: syncBtn
          width: syncLbl.implicitWidth + Style.space(12)
          height: Style.space(22)
          radius: Style.space(5)
          color: syncArea.containsMouse ? Qt.rgba(1, 1, 1, 0.14) : Qt.rgba(1, 1, 1, 0.07)
          Text {
            id: syncLbl
            anchors.centerIn: parent
            text: "同步图标"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
          }
          MouseArea {
            id: syncArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.runAction(["sync"], "已同步全部游戏到应用启动器", false)
          }
        }
      }
    }
  }
}
