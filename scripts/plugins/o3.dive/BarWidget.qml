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
  moduleName: "o3.dive"

  property var diveState: ({
    status: "idle", phase: "idle", title: "XRING Dive", detail: "就绪",
    transcript: "", answer: "", error: "", input_open: false,
    voice_on: false, level: 0, step: 0, max_steps: 15,
    elapsed_ms: 0, model: "", provider: "",
    continuous_dialog: true, decision_enabled: false, ask: null, mark: null
  })
  property bool overlayInputOpen: false
  property bool settingsOpen: false

  property var providersData: ({ current: {}, providers: [], decision_models: [] })
  property string selProvider: "opencode"
  property string selModel: "opencode-go/deepseek-v4.1-flash"
  property string selApiBase: ""
  property bool selVoiceReply: false
  property real selTtsVolume: 0.37
  property bool selContinuous: true
  property bool selDecisionEnabled: false
  property string selDecisionModel: "laya:latest"
  property var providerOptions: [
    { value: "opencode", label: "OpenCode（多模型）" },
    { value: "minimax", label: "MiniMax 中国 (minimaxi.com)" },
    { value: "local", label: "本地 O3 LLM (127.0.0.1:8080)" },
    { value: "custom", label: "自定义 OpenAI 兼容接口" }
  ]
  property var modelOptions: [
    { value: "opencode-go/deepseek-v4.1-flash", label: "opencode-go/deepseek-v4.1-flash（快·推荐）" }
  ]
  property var decisionModelOptions: [
    { value: "laya:latest", label: "laya:latest（自动路由）" },
    { value: "laya:en", label: "laya:en（英文 ModernBERT）" },
    { value: "laya:multilingual", label: "laya:multilingual（多语言 mmBERT）" }
  ]
  property string cfgMsg: ""
  property bool ttsBusy: false

  readonly property string status: String(diveState.status || "idle")
  readonly property string phase: String(diveState.phase || status)
  readonly property bool activeStatus: status !== "idle"
  readonly property bool showOverlay: activeStatus || overlayInputOpen || String(diveState.answer || "").length > 0 || String(diveState.transcript || "").length > 0

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  function updateProviderList(data) {
    if (!data || !data.providers) return
    root.providersData = data
    var cur = data.current || {}
    root.selProvider = String(cur.provider || root.selProvider || "opencode")
    root.selModel = String(cur.model || root.selModel || "")
    root.selApiBase = String(cur.api_base || "")
    root.selVoiceReply = cur.voice_reply === true
    root.selTtsVolume = (cur.tts_volume !== undefined && cur.tts_volume !== null) ? Number(cur.tts_volume) : 0.37
    root.selContinuous = cur.continuous_dialog !== false
    root.selDecisionEnabled = cur.decision_enabled === true
    root.selDecisionModel = String(cur.decision_model || "laya:latest")
    rebuildDropdowns()
  }

  function rebuildDropdowns() {
    var plist = []
    var mlist = []
    var dlist = []
    var provs = (root.providersData && root.providersData.providers) ? root.providersData.providers : []
    var chosen = null
    for (var i = 0; i < provs.length; i++) {
      var p = provs[i]
      plist.push({ value: p.id, label: p.label })
      if (p.id === root.selProvider) chosen = p
    }
    if (chosen && chosen.models) {
      for (var j = 0; j < chosen.models.length; j++) {
        mlist.push({ value: chosen.models[j].id, label: chosen.models[j].label })
      }
    }
    if (root.selModel && !mlist.some(function(m) { return m.value === root.selModel })) {
      mlist.unshift({ value: root.selModel, label: root.selModel })
    }
    var dms = (root.providersData && root.providersData.decision_models) ? root.providersData.decision_models : []
    for (var k = 0; k < dms.length; k++) {
      dlist.push({ value: dms[k].id, label: dms[k].label })
    }
    if (root.selDecisionModel && !dlist.some(function(d) { return d.value === root.selDecisionModel })) {
      dlist.unshift({ value: root.selDecisionModel, label: root.selDecisionModel })
    }
    if (plist.length) root.providerOptions = plist
    if (mlist.length) root.modelOptions = mlist
    if (dlist.length) root.decisionModelOptions = dlist
  }

  function onProviderPicked(newProv) {
    root.selProvider = newProv
    if (newProv === "local") {
      root.selApiBase = "http://127.0.0.1:8080/v1"
    } else if (newProv === "opencode") {
      root.selApiBase = ""
    }
    var provs = (root.providersData && root.providersData.providers) ? root.providersData.providers : []
    for (var i = 0; i < provs.length; i++) {
      if (provs[i].id === newProv) {
        if (provs[i].api_base !== undefined) root.selApiBase = provs[i].api_base
        if (provs[i].models && provs[i].models.length > 0) {
          var match = provs[i].models.some(function(m) { return m.id === root.selModel })
          if (!match) root.selModel = provs[i].models[0].id
        }
        break
      }
    }
    rebuildDropdowns()
  }

  function buildConfigPayload() {
    return {
      provider: root.selProvider,
      model: String(root.selModel).trim(),
      api_base: String(root.selApiBase).trim(),
      voice_reply: root.selVoiceReply,
      tts_volume: root.selTtsVolume,
      continuous_dialog: root.selContinuous,
      decision_enabled: root.selDecisionEnabled,
      decision_model: root.selDecisionModel
    }
  }

  function saveConfig(quiet) {
    var payload = root.buildConfigPayload()
    var jsonStr = JSON.stringify(payload).replace(/'/g, "'\\''")
    saveProc.command = ["bash", "-c", "python3 -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(\"/run/user/1000/o3-dive.sock\"); s.sendall((\"save-config \" + sys.argv[1] + \"\\n\").encode()); print(s.recv(256).decode()); s.close()' '" + jsonStr + "'"]
    saveProc.running = false
    saveProc.running = true
    if (!quiet) {
      root.cfgMsg = "已保存：" + root.selProvider + " / " + root.selModel + " · 音量 " + Math.round(root.selTtsVolume * 100) + "%"
    }
  }

  function fetchProviders() {
    provProc.running = false
    provProc.running = true
  }

  function sendCmd(cmdStr) {
    cmdProc.command = ["/home/droid/.local/bin/mipad-dive", "ask", cmdStr]
    cmdProc.running = false
    cmdProc.running = true
  }

  function sendRaw(sockCmd) {
    sockProc.command = ["bash", "-c", "python3 -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.settimeout(35.0); s.connect(\"/run/user/1000/o3-dive.sock\"); s.sendall((sys.argv[1] + \"\\n\").encode()); print(s.recv(256).decode()); s.close()' '" + sockCmd + "'"]
    sockProc.running = false
    sockProc.running = true
  }

  function sendVoice() { sendRaw("voice") }
  function sendStop() { sendRaw("stop") }
  function sendClear() { sendRaw("clear") }
  function sendApprove() { sendRaw("approve") }
  function sendDeny() { sendRaw("deny") }
  function testTTS() {
    ttsBusy = true
    sendRaw("test-tts " + root.selTtsVolume.toFixed(2))
  }
  function replayTTS() { sendRaw("replay-tts") }

  function toggleInput() {
    overlayInputOpen = !overlayInputOpen
    if (overlayInputOpen) root.settingsOpen = false
  }

  function hideAnswer() {
    overlayInputOpen = false
    sendClear()
    root.diveState = Object.assign({}, root.diveState, { status: "idle", phase: "idle", answer: "", title: "XRING Dive", detail: "就绪", transcript: "", error: "", step: 0, elapsed_ms: 0, mark: null, ask: null })
  }

  function parseState(txt) {
    try {
      var d = JSON.parse(String(txt || "").trim())
      if (!d) return
      root.diveState = d
    } catch (e) {}
  }

  FileView {
    id: stateFile
    path: "/run/user/1000/o3-dive-state.json"
    watchChanges: false
    printErrors: false
    onLoaded: root.parseState(text())
  }

  // Quickshell is launched with QS_DISABLE_FILE_WATCHER=1, so poll the JSON
  // state; faster while active/typing for snappy streaming feedback.
  Timer {
    id: statePollTimer
    interval: {
      if (root.overlayInputOpen || root.activeStatus) return 70
      if (root.showOverlay) return 180
      return 420
    }
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: stateFile.reload()
  }

  Process {
    id: cmdProc
    stdout: SplitParser { onRead: data => {} }
  }

  Process {
    id: provProc
    command: ["/home/droid/.local/bin/mipad-dive", "providers"]
    stdout: SplitParser {
      onRead: data => {
        try {
          var d = JSON.parse(String(data || "").trim())
          if (d && d.providers) root.updateProviderList(d)
        } catch (e) {}
      }
    }
  }

  Process {
    id: saveProc
    stdout: SplitParser {
      onRead: data => {
        root.fetchProviders()
      }
    }
  }

  Process {
    id: sockProc
    stdout: SplitParser {
      onRead: data => {
        root.ttsBusy = false
      }
    }
  }

  Process {
    id: bootProc
    command: ["/home/droid/.local/bin/mipad-dive", "ping"]
    stdout: SplitParser { onRead: data => { root.fetchProviders() } }
  }
  Timer {
    interval: 300
    running: true
    repeat: false
    onTriggered: { if (!bootProc.running) bootProc.running = true }
  }

  // Compact and unobtrusive: no tooltip popups that look like giant windows.
  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    iconComponent: Component {
      Image {
        width: Style.bar.iconCanvas
        height: Style.bar.iconCanvas
        source: Qt.resolvedUrl("assets/xring_mark.png")
        sourceSize.width: 96
        sourceSize.height: 96
        fillMode: Image.PreserveAspectFit
        smooth: true
      }
    }
    active: root.activeStatus || root.overlayInputOpen
    tooltipText: "XRING Dive (" + root.selProvider + "/" + root.selModel + ")\n单击：设置 · 右键：输入/语音 · SUPER+D：语音"
    onPressed: function(btn) {
      if (btn === Qt.LeftButton) {
        root.settingsOpen = !root.settingsOpen
        if (root.settingsOpen) {
          root.overlayInputOpen = false
          root.cfgMsg = ""
          root.fetchProviders()
        }
      } else if (btn === Qt.RightButton) {
        root.toggleInput()
      }
    }
  }

  DiveOverlay {
    id: diveOverlay
    diveState: root.diveState
    inputOpen: root.overlayInputOpen
    onSubmitText: function(txt) {
      root.overlayInputOpen = false
      root.sendCmd(txt)
    }
    onRequestVoice: function() {
      root.overlayInputOpen = false
      root.sendVoice()
    }
    onStopTask: function() {
      root.overlayInputOpen = false
      root.sendStop()
    }
    onCloseInput: function() { root.overlayInputOpen = false }
    onHideAnswer: function() { root.hideAnswer() }
    onReplayTTS: function() { root.replayTTS() }
    onApproveTask: function() { root.sendApprove() }
    onDenyTask: function() { root.sendDeny() }
    onRequestInput: function() { root.overlayInputOpen = true }
  }

  PopupCard {
    id: settingsCard
    anchorItem: button
    bar: root.bar
    owner: root
    open: root.settingsOpen
    contentWidth: settingsCard.fittedContentWidth(Style.space(370))
    contentHeight: settingsCard.fittedContentHeight(settingsCol.implicitHeight)

    Column {
      id: settingsCol
      width: parent.width
      spacing: Style.space(8)

      Row {
        width: parent.width
        spacing: 8
        Text {
          text: "XRING Dive 设置"
          color: Commons.Color.popups.text
          font.family: Style.font.family
          font.pixelSize: 14
          font.bold: true
          anchors.verticalCenter: parent.verticalCenter
        }
        Text {
          text: "◉"
          color: "#6cc8ff"
          font.pixelSize: 14
          anchors.verticalCenter: parent.verticalCenter
        }
      }

      Dropdown {
        width: parent.width
        label: "Provider"
        value: root.selProvider
        options: root.providerOptions
        onChanged: function(v) { root.onProviderPicked(v) }
      }

      Dropdown {
        width: parent.width
        label: "Model"
        value: root.selModel
        options: root.modelOptions
        onChanged: function(v) { root.selModel = v }
      }

      Row {
        width: parent.width
        spacing: 8
        visible: root.selProvider !== "opencode"
        Text {
          text: "API 地址"
          color: Commons.Color.popups.text
          font.family: Style.font.family
          font.pixelSize: 12
          anchors.verticalCenter: parent.verticalCenter
          width: 64
        }
        Rectangle {
          width: parent.width - 72
          height: 30
          radius: 8
          color: Qt.rgba(1, 1, 1, 0.08)
          border.width: 1
          border.color: Qt.rgba(1, 1, 1, 0.16)
          TextInput {
            id: apiBaseInput
            anchors.fill: parent
            anchors.leftMargin: 8
            anchors.rightMargin: 8
            verticalAlignment: TextInput.AlignVCenter
            text: root.selApiBase
            color: Commons.Color.popups.text
            font.family: Style.font.family
            font.pixelSize: 11
            onTextChanged: root.selApiBase = text
          }
        }
      }

      Rectangle {
        width: parent.width
        height: 1
        color: Qt.rgba(1, 1, 1, 0.08)
      }

      Row {
        width: parent.width
        spacing: 10
        Text {
          text: "语音播报"
          color: Commons.Color.popups.text
          font.family: Style.font.family
          font.pixelSize: 12
          anchors.verticalCenter: parent.verticalCenter
          width: 84
        }
        ToggleSwitch {
          checked: root.selVoiceReply
          onToggled: {
            root.selVoiceReply = !root.selVoiceReply
            root.saveConfig(true)
          }
        }
        Item { width: 1; height: 1 }
        Text {
          text: "连续对话"
          color: Commons.Color.popups.text
          font.family: Style.font.family
          font.pixelSize: 12
          anchors.verticalCenter: parent.verticalCenter
        }
        ToggleSwitch {
          checked: root.selContinuous
          onToggled: {
            root.selContinuous = !root.selContinuous
            root.saveConfig(true)
            root.cfgMsg = root.selContinuous ? "连续对话：开启（回答后自动继续聆听）" : "连续对话：关闭"
          }
        }
      }

      Row {
        width: parent.width
        spacing: 8
        Text {
          text: "播报音量"
          color: Commons.Color.popups.text
          font.family: Style.font.family
          font.pixelSize: 12
          anchors.verticalCenter: parent.verticalCenter
          width: 64
        }
        Rectangle {
          id: volTrack
          width: parent.width - 116
          height: 8
          radius: 4
          anchors.verticalCenter: parent.verticalCenter
          color: Qt.rgba(1, 1, 1, 0.15)

          Rectangle {
            width: parent.width * root.selTtsVolume
            height: parent.height
            radius: 4
            color: "#3a8bff"
          }
          Rectangle {
            width: 14
            height: 14
            radius: 7
            color: "#ffffff"
            border.width: 1
            border.color: "#2d7ff9"
            anchors.verticalCenter: parent.verticalCenter
            x: Math.max(0, Math.min(volTrack.width - width, volTrack.width * root.selTtsVolume - width / 2))
          }
          MouseArea {
            id: volArea
            anchors.fill: parent
            anchors.margins: -8
            cursorShape: Qt.PointingHandCursor
            property bool dragging: false
            function setFromX(px) {
              var v = (px - 8) / volTrack.width
              root.selTtsVolume = Math.max(0, Math.min(1, v))
            }
            onPressed: function(mouse) { dragging = true; setFromX(mouse.x) }
            onPositionChanged: function(mouse) { if (dragging) setFromX(mouse.x) }
            onReleased: function(mouse) {
              dragging = false
              setFromX(mouse.x)
              root.saveConfig(true)
              root.cfgMsg = "播报音量已设为 " + Math.round(root.selTtsVolume * 100) + "%"
            }
          }
        }
        Text {
          width: 36
          anchors.verticalCenter: parent.verticalCenter
          horizontalAlignment: Text.AlignRight
          text: Math.round(root.selTtsVolume * 100) + "%"
          color: "#cfe2ff"
          font.family: Style.font.family
          font.pixelSize: 11
        }
      }

      Rectangle {
        width: parent.width
        height: 1
        color: Qt.rgba(1, 1, 1, 0.08)
      }

      Row {
        width: parent.width
        spacing: 10
        Text {
          text: "决策模型加速"
          color: Commons.Color.popups.text
          font.family: Style.font.family
          font.pixelSize: 12
          anchors.verticalCenter: parent.verticalCenter
          width: 84
        }
        ToggleSwitch {
          checked: root.selDecisionEnabled
          onToggled: {
            root.selDecisionEnabled = !root.selDecisionEnabled
            root.saveConfig(true)
            root.cfgMsg = root.selDecisionEnabled ? "决策模型：开启（执行工具前用 ollaya 风控）" : "决策模型：关闭"
          }
        }
        Text {
          text: "ollaya 本地判断 · 高风险自动暂停"
          color: "#8d97ab"
          font.family: Style.font.family
          font.pixelSize: 11
          anchors.verticalCenter: parent.verticalCenter
        }
      }

      Dropdown {
        width: parent.width
        label: "决策模型"
        value: root.selDecisionModel
        options: root.decisionModelOptions
        opacity: root.selDecisionEnabled ? 1.0 : 0.6
        onChanged: function(v) { root.selDecisionModel = v }
      }

      Row {
        width: parent.width
        spacing: 8
        Rectangle {
          height: 30
          width: 92
          radius: 8
          color: saveArea.pressed ? "#085bd0" : "#0a6cf0"
          Text {
            anchors.centerIn: parent
            text: "保存设置"
            color: "#fff"
            font.family: Style.font.family
            font.pixelSize: 12
            font.bold: true
          }
          MouseArea {
            id: saveArea
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: root.saveConfig(false)
          }
        }
        Rectangle {
          height: 30
          width: 84
          radius: 8
          color: testArea.pressed ? Qt.rgba(1, 1, 1, 0.22) : Qt.rgba(1, 1, 1, 0.12)
          Text {
            anchors.centerIn: parent
            text: "测试语音"
            color: Commons.Color.popups.text
            font.family: Style.font.family
            font.pixelSize: 12
          }
          MouseArea {
            id: testArea
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: root.testTTS()
          }
        }
        Rectangle {
          height: 30
          width: 76
          radius: 8
          color: voiceArea.pressed ? Qt.rgba(1, 1, 1, 0.22) : Qt.rgba(1, 1, 1, 0.12)
          Text {
            anchors.centerIn: parent
            text: "打开语音"
            color: Commons.Color.popups.text
            font.family: Style.font.family
            font.pixelSize: 12
          }
          MouseArea {
            id: voiceArea
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: { root.settingsOpen = false; root.sendVoice() }
          }
        }
      }

      Text {
        visible: root.cfgMsg.length > 0
        width: parent.width
        text: root.cfgMsg
        color: "#3ddc84"
        font.family: Style.font.family
        font.pixelSize: 11
        wrapMode: Text.Wrap
      }
    }
  }
}
