import QtQuick
import QtQuick.Controls
import Quickshell
import Quickshell.Io
import qs.Commons
import qs.Commons as Commons
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.llm"

  readonly property color foreground: bar ? bar.foreground : Commons.Color.popups.text
  readonly property color dim: Qt.darker(foreground, 1.45)
  readonly property color accent: Commons.Color.accent
  readonly property color okColor: "#3DDC84"
  readonly property color npuColor: "#FF8A3D"
  readonly property color warnColor: "#F5A623"
  readonly property color errColor: "#FF5C5C"
  readonly property string fontFamily: bar ? bar.fontFamily : Style.font.family

  property bool opened: false
  property bool running: false
  property bool busy: false
  property bool npuRunning: false
  property bool npuSidecar: false
  property bool npuBusy: false
  property bool smallRouter: false
  property bool smallVision: false
  property bool smallCpm: false
  property bool smallBusy: false
  property string activeModel: ""
  property string activeAlias: ""
  property string activeBackend: "cpu"
  property string selectedBackend: "cpu"
  property int availMb: 0
  property int serverPid: 0
  property string statusError: ""
  property string copyHint: ""

  readonly property var models: [
    { key: "qwen35-0.8b",  name: "Qwen3.5-0.8B 快路由", shortName: "0.8B", meta: "484M · 意图路由/极速中文 · :8083", speedCpu: "75 ms", speedVk: "—", rec: "cpu" },
    { key: "minicpm5-1b",  name: "MiniCPM5-1B 快答", shortName: "CPM5-1B", meta: "657M · 本地中文问答/翻译 · :8084", speedCpu: "~0.1s", speedVk: "—", rec: "cpu" },
    { key: "lfm25-vl-450m", name: "LFM2.5-VL-450M 视觉", shortName: "VL-450M", meta: "219M+103M · 本地看屏速览 · :8082", speedCpu: "~1s", speedVk: "—", rec: "cpu" },
    { key: "lfm3-1.7b",    name: "LFM3-1.7B 轻量主脑", shortName: "1.7B", meta: "1001M · 备用本地对话 · :8080", speedCpu: "36 t/s", speedVk: "—", rec: "cpu" }
  ]

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  function shortLabelFor(key) {
    for (var i = 0; i < models.length; i++) {
      if (models[i].key === key) return models[i].shortName
    }
    return key ? key.slice(0, 6) : "AI"
  }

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

  function applyStatus(text) {
    try {
      var d = JSON.parse(String(text || "").trim())
      if (!d) return
      root.running = !!d.running
      root.npuRunning = !!d.npu_running
      root.npuSidecar = !!d.npu_sidecar
      root.serverPid = Number(d.pid || 0)
      root.activeModel = String(d.model || "")
      root.activeAlias = String(d.alias || "")
      root.activeBackend = String(d.backend || "")
      root.availMb = Number(d.avail_mb || 0)
      root.smallRouter = !!d.small_router
      root.smallVision = !!d.small_vision
      root.smallCpm = !!d.small_cpm
    } catch (e) {}
  }

  function refreshStatus() {
    if (statusProc.running) return
    statusProc.buf = ""
    statusProc.running = true
  }

  function startModel(key, backend) {
    if (root.busy) return
    var b = backend || root.selectedBackend || "cpu"
    var th = (b === "cpu") ? "6" : "4"
    root.busy = true
    root.statusError = ""
    root.activeModel = key
    root.activeBackend = b
    actionProc.isStop = false
    actionProc.buf = ""
    actionProc.command = ["/usr/local/bin/o3-llm", "start", key, b, "8080", "127.0.0.1", th]
    actionProc.running = false
    actionProc.running = true
  }

  function stopServer() {
    if (root.busy) return
    root.busy = true
    root.statusError = ""
    actionProc.isStop = true
    actionProc.buf = ""
    actionProc.command = ["/usr/local/bin/o3-llm", "stop"]
    actionProc.running = false
    actionProc.running = true
  }

  function toggleNpu() {
    if (root.npuBusy) return
    root.npuBusy = true
    root.statusError = ""
    npuProc.isStop = root.npuRunning
    npuProc.buf = ""
    npuProc.command = ["/usr/local/bin/o3-rag", root.npuRunning ? "stop" : "start"]
    npuProc.running = false
    npuProc.running = true
  }

  function smallAction(action) {
    if (root.smallBusy) return
    root.smallBusy = true
    root.statusError = ""
    smallProc.action = action
    smallProc.running = false
    smallProc.running = true
  }

  function copyApiUrl() {
    copyProc.running = false
    copyProc.running = true
    root.copyHint = "已复制"
    copyHintTimer.restart()
  }

  Timer {
    id: pollTimer
    interval: root.opened || root.busy || root.npuBusy ? 1500 : 4000
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: root.refreshStatus()
  }

  Timer {
    id: copyHintTimer
    interval: 1600
    repeat: false
    onTriggered: root.copyHint = ""
  }

  Process {
    id: statusProc
    property string buf: ""
    command: ["/usr/local/bin/o3-llm", "status-json"]
    stdout: SplitParser { onRead: data => statusProc.buf += data }
    onExited: root.applyStatus(statusProc.buf)
  }

  Process {
    id: actionProc
    property bool isStop: false
    property string buf: ""
    stdout: SplitParser { onRead: data => actionProc.buf += data + "\n" }
    stderr: SplitParser { onRead: data => actionProc.buf += data + "\n" }
    onExited: function(exitCode) {
      root.busy = false
      if (exitCode !== 0 && !actionProc.isStop) {
        var lines = String(actionProc.buf || "").trim().split("\n")
        root.statusError = lines.length > 0 ? lines[lines.length - 1].slice(0, 72) : "启动失败"
      } else {
        root.statusError = ""
      }
      root.refreshStatus()
    }
  }

  Process {
    id: npuProc
    property bool isStop: false
    property string buf: ""
    stdout: SplitParser { onRead: data => npuProc.buf += data + "\n" }
    stderr: SplitParser { onRead: data => npuProc.buf += data + "\n" }
    onExited: function(exitCode) {
      root.npuBusy = false
      if (exitCode !== 0 && !npuProc.isStop) {
        var lines = String(npuProc.buf || "").trim().split("\n")
        root.statusError = lines.length > 0 ? ("NPU: " + lines[lines.length - 1].slice(0, 66)) : "NPU 启动失败"
      } else {
        root.statusError = ""
      }
      root.refreshStatus()
    }
  }

  Process {
    id: smallProc
    property string action: "start"
    command: ["/usr/local/bin/o3-small-models", smallProc.action]
    stdout: SplitParser { onRead: data => {} }
    stderr: SplitParser { onRead: data => {} }
    onExited: function(exitCode) {
      root.smallBusy = false
      if (exitCode !== 0) root.statusError = "小模型切换失败"
      root.refreshStatus()
    }
  }

  Process {
    id: copyProc
    command: ["sh", "-c", "printf 'http://127.0.0.1:8080/v1' | wl-copy 2>/dev/null || true"]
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
    id: llmIconComponent
    Item {
      width: 24
      height: 24
      Canvas {
        anchors.fill: parent
        antialiasing: true
        readonly property color fgColor: (root.busy || root.npuBusy)
          ? root.warnColor
          : (root.running ? root.okColor : (root.npuRunning ? root.npuColor : ((button.active && button.useActiveColor) ? button.foreground : root.dim)))
        readonly property color dotColor: root.npuRunning ? root.npuColor : fgColor
        onFgColorChanged: requestPaint()
        onDotColorChanged: requestPaint()
        Component.onCompleted: requestPaint()
        onPaint: {
          var ctx = getContext("2d")
          ctx.clearRect(0, 0, width, height)
          var c = String(fgColor)
          ctx.fillStyle = c
          ctx.strokeStyle = c
          ctx.lineWidth = 1.6
          // 4-point AI sparkle star centered
          ctx.beginPath()
          ctx.moveTo(12, 3.2)
          ctx.quadraticCurveTo(13.2, 10.6, 20.8, 12)
          ctx.quadraticCurveTo(13.2, 13.4, 12, 20.8)
          ctx.quadraticCurveTo(10.8, 13.4, 3.2, 12)
          ctx.quadraticCurveTo(10.8, 10.6, 12, 3.2)
          ctx.closePath()
          if (root.running || root.busy) {
            ctx.fill()
          } else {
            ctx.stroke()
          }
          // Small top-right satellite spark (lights orange when NPU copilot is active)
          ctx.fillStyle = String(dotColor)
          ctx.beginPath()
          ctx.arc(18.6, 5.4, root.npuRunning ? 2.1 : 1.5, 0, Math.PI * 2)
          ctx.fill()
        }
      }
    }
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    iconComponent: llmIconComponent
    labelText: (root.busy || root.npuBusy || root.smallBusy)
      ? "..."
      : (root.smallRouter || root.smallVision || root.smallCpm
          ? ("0.8B" + (root.smallCpm ? "+1B" : "") + (root.smallVision ? "+V" : "") + (root.npuRunning ? "+N" : ""))
          : (root.running
              ? (root.shortLabelFor(root.activeModel) + (root.npuRunning ? "+N" : ""))
              : (root.npuRunning ? "NPU" : "")))
    active: root.opened || root.running || root.npuRunning || root.smallRouter || root.smallVision || root.smallCpm
    tooltipText: (root.busy || root.npuBusy)
      ? "本地 AI / NPU 切换中..."
      : (root.running
          ? ("本地小模型: 0.8B路由=" + (root.smallRouter ? "ON" : "OFF") + " · 450M视觉=" + (root.smallVision ? "ON" : "OFF") + " · 1B快答=" + (root.smallCpm ? "ON" : "OFF")
             + "\n主模型: " + (root.running ? (root.activeModel + " (:8080)") : "停止")
             + (root.npuRunning ? "\nNPU 副驾: 运行中 (:8081)" : "")
             + (root.npuSidecar ? "\nNPU 视觉侧车: 就绪" : "")
             + "\n左键: 管理/启动 ≤1B 小模型")
          : (root.npuRunning
              ? "NPU 副驾运行中 (:8081 · 空闲 0% CPU)\n左键: 打开控制面板"
              : "本地 AI 已停止（按需启动 · 0 内存占用）\n左键: 选择并启动模型 / NPU 副驾"))
    onPressed: function(btn) {
      if (btn === Qt.RightButton) {
        if (root.running) root.stopServer()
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
    contentWidth: card.fittedContentWidth(Style.space(356))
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
            text: "本地 AI (O3 LLM)"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size + 1)
            font.weight: Font.DemiBold
          }
          Text {
            text: root.busy
              ? "正在切换模型服务，请稍候..."
              : ("小模型: 0.8B " + (root.smallRouter ? "ON" : "OFF") + " · 1B " + (root.smallCpm ? "ON" : "OFF") + " · 450M " + (root.smallVision ? "ON" : "OFF") + " · 主模型: " + (root.running ? "ON" : "OFF") + " · 可用 " + (root.availMb / 1024).toFixed(1) + "G")
            color: root.running ? root.okColor : (root.busy ? root.warnColor : root.dim)
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 2)
          }
        }
        Rectangle {
          id: stopBtn
          visible: root.running || root.busy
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
            text: "停止"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 2)
          }
          MouseArea {
            id: stopArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.stopServer()
          }
        }
      }

      // Backend toggle: CPU 6-core vs Host Mali Vulkan
      Row {
        width: parent.width
        spacing: Style.space(8)
        Repeater {
          model: [
            { id: "cpu",    label: "CPU 6核 (KleidiAI)" },
            { id: "vulkan", label: "Mali 闭源 GPU" }
          ]
          Rectangle {
            readonly property bool selected: root.selectedBackend === modelData.id
            width: (contentColumn.width - Style.space(8)) / 2
            height: Style.space(30)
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
              onClicked: root.selectedBackend = modelData.id
            }
          }
        }
      }

      // Model cards
      Column {
        width: parent.width
        spacing: Style.space(6)
        Repeater {
          model: root.models
          Rectangle {
            id: rowCard
            readonly property bool isActive: root.running && root.activeModel === modelData.key
            readonly property bool isBackendSame: isActive && root.activeBackend === root.selectedBackend
            readonly property string shownSpeed: root.selectedBackend === "vulkan" ? modelData.speedVk : modelData.speedCpu
            width: contentColumn.width
            height: Style.space(44)
            radius: Style.space(8)
            color: isActive
              ? Qt.rgba(0.24, 0.86, 0.52, 0.15)
              : (rowArea.containsMouse ? Qt.rgba(1, 1, 1, 0.11) : Qt.rgba(1, 1, 1, 0.05))
            border.width: 1
            border.color: isActive
              ? Qt.rgba(0.24, 0.86, 0.52, 0.58)
              : (rowArea.containsMouse ? Qt.rgba(1, 1, 1, 0.20) : Qt.rgba(1, 1, 1, 0.08))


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
                color: rowCard.isActive ? root.okColor : (modelData.rec === root.selectedBackend ? root.accent : Qt.rgba(1, 1, 1, 0.22))
              }

              Column {
                width: parent.width - Style.space(7) - speedBadge.width - Style.space(16)
                anchors.verticalCenter: parent.verticalCenter
                spacing: Style.space(1)
                Text {
                  text: modelData.name + (rowCard.isActive ? " · 运行中" : "")
                  color: root.foreground
                  font.family: root.fontFamily
                  font.pixelSize: Math.round(Style.font.size - 1)
                  font.weight: rowCard.isActive ? Font.DemiBold : Font.Medium
                  elide: Text.ElideRight
                  width: parent.width
                }
                Text {
                  text: modelData.meta
                  color: root.dim
                  font.family: root.fontFamily
                  font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
                  elide: Text.ElideRight
                  width: parent.width
                }
              }

              Text {
                id: speedBadge
                anchors.verticalCenter: parent.verticalCenter
                text: rowCard.shownSpeed
                color: rowCard.isActive ? root.okColor : root.dim
                font.family: root.fontFamily
                font.pixelSize: Math.max(10, Math.round(Style.font.size - 3))
                font.weight: Font.Medium
              }
            }

            MouseArea {
              id: rowArea
              anchors.fill: parent
              hoverEnabled: true
              cursorShape: root.busy ? Qt.BusyCursor : Qt.PointingHandCursor
              onClicked: {
                if (root.busy) return
                if (rowCard.isBackendSame) {
                  root.stopServer()
                } else {
                  root.startModel(modelData.key, root.selectedBackend)
                }
              }
            }
          }
        }
      }

      // Local ≤1B small-model layer (Qwen3.5-0.8B router :8083 + MiniCPM5-1B chat :8084 + LFM2.5-VL-450M vision :8082)
      Rectangle {
        id: smallCard
        width: contentColumn.width
        height: Style.space(46)
        radius: Style.space(8)
        readonly property bool anySmall: root.smallRouter || root.smallVision || root.smallCpm
        color: anySmall
          ? Qt.rgba(0.30, 0.72, 1.0, 0.14)
          : (smallArea.containsMouse ? Qt.rgba(1, 1, 1, 0.11) : Qt.rgba(1, 1, 1, 0.05))
        border.width: 1
        border.color: anySmall
          ? Qt.rgba(0.30, 0.72, 1.0, 0.55)
          : (smallArea.containsMouse ? Qt.rgba(1, 1, 1, 0.20) : Qt.rgba(1, 1, 1, 0.08))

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
            color: root.smallBusy ? root.warnColor : (smallCard.anySmall ? root.okColor : Qt.rgba(1, 1, 1, 0.24))
          }

          Column {
            width: parent.width - Style.space(7) - smallBadge.width - Style.space(16)
            anchors.verticalCenter: parent.verticalCenter
            spacing: Style.space(1)
            Text {
              text: "本地 ≤1B 小模型 (0.8B :8083 · 1B :8084 · 450M :8082)"
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: Math.round(Style.font.size - 1)
              font.weight: smallCard.anySmall ? Font.DemiBold : Font.Medium
              elide: Text.ElideRight
              width: parent.width
            }
            Text {
              text: root.smallBusy
                ? "正在切换小模型..."
                : ("Qwen0.8B " + (root.smallRouter ? "运行中" : "停") + " · MiniCPM1B " + (root.smallCpm ? "运行中" : "停") + " · LFM450M " + (root.smallVision ? "运行中" : "停"))
              color: smallCard.anySmall ? root.okColor : root.dim
              font.family: root.fontFamily
              font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
              elide: Text.ElideRight
              width: parent.width
            }
          }

          Rectangle {
            id: smallBadge
            width: smallBadgeLbl.implicitWidth + Style.space(12)
            height: Style.space(22)
            radius: Style.space(5)
            anchors.verticalCenter: parent.verticalCenter
            color: smallCard.anySmall ? Qt.rgba(0.30, 0.72, 1.0, 0.26) : Qt.rgba(1, 1, 1, 0.09)
            Text {
              id: smallBadgeLbl
              anchors.centerIn: parent
              text: root.smallBusy ? "..." : (smallCard.anySmall ? "停止" : "启动")
              color: smallCard.anySmall ? "#9ad8ff" : root.foreground
              font.family: root.fontFamily
              font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
              font.weight: Font.Medium
            }
          }
        }

        MouseArea {
          id: smallArea
          anchors.fill: parent
          hoverEnabled: true
          cursorShape: root.smallBusy ? Qt.BusyCursor : Qt.PointingHandCursor
          onClicked: root.smallAction(smallCard.anySmall ? "stop" : "start")
        }
      }

      // XRING O3 NPU Assist Copilot (:8081) toggle card
      Rectangle {
        id: npuCard
        width: contentColumn.width
        height: Style.space(46)
        radius: Style.space(8)
        color: root.npuRunning
          ? Qt.rgba(1.0, 0.54, 0.24, 0.16)
          : (npuArea.containsMouse ? Qt.rgba(1, 1, 1, 0.11) : Qt.rgba(1, 1, 1, 0.05))
        border.width: 1
        border.color: root.npuRunning
          ? Qt.rgba(1.0, 0.54, 0.24, 0.62)
          : (npuArea.containsMouse ? Qt.rgba(1, 1, 1, 0.20) : Qt.rgba(1, 1, 1, 0.08))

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
            color: root.npuBusy ? root.warnColor : (root.npuRunning ? root.npuColor : Qt.rgba(1, 1, 1, 0.24))
          }

          Column {
            width: parent.width - Style.space(7) - npuBadge.width - Style.space(16)
            anchors.verticalCenter: parent.verticalCenter
            spacing: Style.space(1)
            Text {
              text: "XRING NPU 辅助副驾 (:8081)"
              color: root.foreground
              font.family: root.fontFamily
              font.pixelSize: Math.round(Style.font.size - 1)
              font.weight: root.npuRunning ? Font.DemiBold : Font.Medium
              elide: Text.ElideRight
              width: parent.width
            }
            Text {
              text: root.npuBusy
                ? "正在切换 NPU 引擎..."
                : (root.npuRunning
                    ? "运行中 · 混合 RAG/Embedding · 空闲 0% CPU"
                    : "已停止 · 按需启动 (BM25 + NPU 语义检索)")
              color: root.npuRunning ? root.npuColor : root.dim
              font.family: root.fontFamily
              font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
              elide: Text.ElideRight
              width: parent.width
            }
          }

          Rectangle {
            id: npuBadge
            width: npuBadgeLbl.implicitWidth + Style.space(12)
            height: Style.space(22)
            radius: Style.space(5)
            anchors.verticalCenter: parent.verticalCenter
            color: root.npuRunning ? Qt.rgba(1.0, 0.54, 0.24, 0.28) : Qt.rgba(1, 1, 1, 0.09)
            Text {
              id: npuBadgeLbl
              anchors.centerIn: parent
              text: root.npuBusy ? "..." : (root.npuRunning ? "停止" : "开启")
              color: root.npuRunning ? root.npuColor : root.foreground
              font.family: root.fontFamily
              font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
              font.weight: Font.Medium
            }
          }
        }

        MouseArea {
          id: npuArea
          anchors.fill: parent
          hoverEnabled: true
          cursorShape: root.npuBusy ? Qt.BusyCursor : Qt.PointingHandCursor
          onClicked: root.toggleNpu()
        }
      }

      // Error banner if any
      Text {
        visible: root.statusError.length > 0
        width: parent.width
        wrapMode: Text.Wrap
        text: "⚠ " + root.statusError
        color: root.errColor
        font.family: root.fontFamily
        font.pixelSize: Math.max(10, Math.round(Style.font.size - 3))
      }

      // Footer API endpoint row
      Row {
        width: parent.width
        spacing: Style.space(6)
        Text {
          width: parent.width - copyBtn.width - Style.space(6)
          anchors.verticalCenter: parent.verticalCenter
          text: "小模型 :8083/:8084/:8082 · LLM :8080" + (root.npuRunning ? " · NPU :8081" : "")
          color: root.dim
          font.family: root.fontFamily
          font.pixelSize: Math.max(10, Math.round(Style.font.size - 3))
        }
        Rectangle {
          id: copyBtn
          width: copyLbl.implicitWidth + Style.space(12)
          height: Style.space(22)
          radius: Style.space(5)
          color: copyArea.containsMouse ? Qt.rgba(1, 1, 1, 0.14) : Qt.rgba(1, 1, 1, 0.07)
          Text {
            id: copyLbl
            anchors.centerIn: parent
            text: root.copyHint.length > 0 ? root.copyHint : "复制地址"
            color: root.copyHint.length > 0 ? root.okColor : root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.max(9, Math.round(Style.font.size - 3))
          }
          MouseArea {
            id: copyArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.copyApiUrl()
          }
        }
      }
    }
  }
}
