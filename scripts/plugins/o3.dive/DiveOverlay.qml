import QtQuick
import QtQuick.Controls
import Quickshell
import Quickshell.Io
import Quickshell.Wayland
import qs.Commons

// XRING Dive overlay — compact top-edge assistant inspired by Skydive Linux:
// XRING ring orb + slim glass status/input pill, dark answer bubble, amber
// confirmation card, and a click-through full-screen target ring / pointer.
Item {
  id: root
  property var diveState: ({})
  property bool inputOpen: false
  property string draftText: ""
  property bool focusPrimed: false
  property bool focusSeen: false

  signal submitText(string text)
  signal requestVoice()
  signal stopTask()
  signal closeInput()
  signal hideAnswer()
  signal replayTTS()
  signal approveTask()
  signal denyTask()
  signal requestInput()

  readonly property string status: String(diveState.status || "idle")
  readonly property bool voiceOn: !!diveState.voice_on || status === "listening" || status === "transcribing"
  readonly property bool asking: status === "asking" || !!diveState.ask
  readonly property bool thinking: status === "thinking" || status === "transcribing"
  readonly property bool acting: status === "acting"
  readonly property bool failed: status === "error"
  readonly property bool done: status === "done"
  readonly property bool busy: thinking || acting
  readonly property real level: Math.max(0, Math.min(1, Number(diveState.level || 0)))
  readonly property string titleText: String(diveState.title || "XRING Dive")
  readonly property string detailText: String(diveState.detail || "")
  readonly property string transcriptText: String(diveState.transcript || "")
  readonly property string answerText: String(diveState.answer || "")
  readonly property string errorText: String(diveState.error || "")
  readonly property string streamText: String(diveState.stream || "")
  readonly property string modelName: String(diveState.model || "")
  readonly property int stepNum: Number(diveState.step || 0)
  readonly property int maxSteps: Number(diveState.max_steps || 15)
  readonly property int elapsedMs: Number(diveState.elapsed_ms || 0)
  readonly property int askLeft: Number(diveState.ask_left || 0)
  readonly property var askObj: diveState.ask || null
  readonly property var markObj: diveState.mark || null

  readonly property bool showTop: status !== "idle" || inputOpen || answerText.length > 0 || transcriptText.length > 0 || asking
  readonly property bool showAnswer: answerText.length > 0 && !asking && !inputOpen
  readonly property bool showHint: !inputOpen && !showAnswer && !asking && showTop && (detailText.length > 0 || transcriptText.length > 0)
  readonly property bool showPillStatus: showTop && !inputOpen

  readonly property string stateName: {
    if (asking) return "asking"
    if (failed) return "failed"
    if (voiceOn) return "listening"
    if (acting) return "acting"
    if (thinking) return "thinking"
    if (done) return "done"
    return "idle"
  }

  readonly property int statusPillW: {
    var want = Math.max(titleText.length * 13, detailText.length * 8)
    return Math.max(132, Math.min(286, 76 + want))
  }
  readonly property int answerW: Math.min(372, mainWin.width > 40 ? mainWin.width - 24 : 372)
  readonly property int answerH: Math.max(44, Math.min(176, ansCol.implicitHeight + 20))
  readonly property int askW: Math.min(336, mainWin.width > 40 ? mainWin.width - 24 : 336)
  readonly property int hintH: Math.max(24, Math.min(40, hintTxt.implicitHeight + 10))
  readonly property int pillW: inputOpen ? Math.min(330, mainWin.width > 80 ? mainWin.width - 80 : 330) : 0
  readonly property int rowW: 44 + 8 + (inputOpen ? pillW : (showPillStatus ? statusPillW : 0))
  readonly property int totalW: Math.max(rowW, showAnswer ? answerW : 0, asking ? askW : 0)
  readonly property int totalH: {
    if (!showTop) return 0
    var h = 44
    if (showAnswer) h = 44 + 8 + answerH
    else if (asking) h = 44 + 8 + 124
    else if (showHint) h = 44 + 6 + hintH
    return h
  }

  // Mark TTL & repaint clock
  property real markAge: 0
  readonly property bool markActive: {
    if (!markObj) return false
    var ts = Number(markObj.ts || 0)
    if (ts <= 0) return true
    return markAge < 1.75
  }
  onMarkObjChanged: {
    var ts = Number(markObj && markObj.ts || 0)
    markAge = ts > 0 ? Math.max(0, (Date.now() / 1000) - ts) : 0
  }
  Timer {
    interval: 33
    repeat: true
    triggeredOnStart: true
    running: root.markActive
    onTriggered: {
      var ts = Number(root.markObj && root.markObj.ts || 0)
      root.markAge = ts > 0 ? Math.max(0, (Date.now() / 1000) - ts) : 0
      markCanvas.requestPaint()
      if (!root.markActive) stop()
    }
  }

  // Hide overlay while a screenshot is taken so the model only sees desktop UI.
  // Quickshell runs with QS_DISABLE_FILE_WATCHER=1, so poll the tiny flag file
  // only while the assistant overlay is visible.
  property string hideFlag: ""
  FileView {
    id: hideFile
    path: "/run/user/1000/o3-dive-hide-shot"
    watchChanges: false
    printErrors: false
    onLoaded: root.hideFlag = String(text() || "").trim()
  }
  Timer {
    interval: 24
    repeat: true
    running: root.showTop || root.inputOpen || root.markActive
    triggeredOnStart: true
    onTriggered: hideFile.reload()
  }
  readonly property bool concealed: hideFlag === "1" && !root.inputOpen

  Component.onCompleted: hideFile.reload()

  function submit() {
    var t = textField.text.trim()
    if (!t.length) return
    root.submitText(t)
    textField.text = ""
    root.draftText = ""
  }

  function openTextInput() {
    if (asking) return
    textField.text = ""
    requestInput()
  }

  onInputOpenChanged: {
    if (inputOpen) {
      focusPrimed = false
      focusSeen = false
      focusTimer.restart()
      focusPrimeTimer.restart()
    } else {
      focusPrimed = false
      textField.focus = false
    }
  }

  Timer {
    id: focusTimer
    interval: 70
    repeat: false
    onTriggered: {
      if (root.inputOpen) textField.forceActiveFocus()
    }
  }

  Timer {
    id: focusPrimeTimer
    interval: 160
    repeat: false
    onTriggered: {
      if (!root.inputOpen) return
      root.focusPrimed = true
      Qt.callLater(function() {
        if (root.inputOpen) textField.forceActiveFocus()
      })
      // If the compositor did not give the surface keyboard focus (e.g. a
      // panel window is already mapped without focus), re-prime once more.
      focusPrimeRetry.restart()
    }
  }

  Timer {
    id: focusPrimeRetry
    interval: 220
    repeat: false
    onTriggered: {
      if (!root.inputOpen || root.focusSeen) return
      root.focusPrimed = false
      focusPrimeTimer.restart()
    }
  }

  // ---------------------------------------------------- Main compact overlay window
  PanelWindow {
    id: mainWin
    visible: root.showTop
    color: "transparent"
    WlrLayershell.layer: WlrLayer.Overlay
    // Prime with Exclusive briefly when opening so Hyprland hands keyboard
    // focus to the already-mapped overlay, then settle on OnDemand so other
    // windows remain clickable.
    WlrLayershell.keyboardFocus: root.inputOpen
      ? (root.focusPrimed ? WlrKeyboardFocus.OnDemand : WlrKeyboardFocus.Exclusive)
      : WlrKeyboardFocus.None
    WlrLayershell.exclusionMode: ExclusionMode.Ignore
    WlrLayershell.namespace: "o3-dive-overlay"
    onBackingWindowVisibleChanged: {
      if (backingWindowVisible && root.inputOpen) {
        root.focusPrimed = false
        focusPrimeTimer.restart()
      }
    }
    anchors {
      top: true
      left: true
      right: true
    }
    margins {
      top: 30
    }
    implicitHeight: root.totalH + 4
    mask: Region {
      Region { item: (!root.concealed && root.showTop) ? rowItem : null }
      Region { item: (!root.concealed && root.showAnswer) ? answerCard : null }
      Region { item: (!root.concealed && root.asking) ? askCard : null }
      Region { item: (!root.concealed && root.showHint) ? hintBox : null }
    }

    Item {
      id: stack
      opacity: root.concealed ? 0 : 1
      anchors.horizontalCenter: parent.horizontalCenter
      anchors.top: parent.top
      width: root.totalW
      height: root.totalH

      // Top row: orb + pill
      Row {
        id: rowItem
        visible: root.showTop
        width: Math.min(parent.width, root.rowW)
        height: 44
        spacing: 8
        anchors.horizontalCenter: parent.horizontalCenter

        Item {
          id: orbWrap
          width: 44
          height: 44
          anchors.verticalCenter: parent.verticalCenter
          scale: root.voiceOn ? (1.0 + 0.14 * root.level) : (orbArea.pressed ? 0.94 : 1.0)
          Behavior on scale { NumberAnimation { duration: 90; easing.type: Easing.OutCubic } }

          // Animated pulse rings (listening / thinking)
          Rectangle {
            anchors.centerIn: parent
            width: 42 + 20 * root.level
            height: width
            radius: width / 2
            color: "transparent"
            border.width: 2
            border.color: Qt.rgba(0.30, 0.71, 1.0, root.voiceOn ? 0.34 + 0.50 * root.level : 0)
            visible: root.voiceOn
            Behavior on width { NumberAnimation { duration: 70 } }
          }
          Rectangle {
            anchors.centerIn: parent
            width: 42 + 38 * root.level
            height: width
            radius: width / 2
            color: "transparent"
            border.width: 1.4
            border.color: Qt.rgba(0.30, 0.71, 1.0, root.voiceOn ? Math.max(0, root.level * 0.80 - 0.08) : 0)
            visible: root.voiceOn
            Behavior on width { NumberAnimation { duration: 95 } }
          }

          // Soft glow disc
          Rectangle {
            anchors.centerIn: parent
            width: 38; height: 38; radius: 19
            color: root.failed ? Qt.rgba(0.90, 0.22, 0.22, 0.20)
              : (root.asking ? Qt.rgba(1.0, 0.69, 0.125, 0.20)
                : Qt.rgba(0.30, 0.60, 1.0, 0.18))
            visible: root.busy || root.voiceOn || root.asking || root.failed
          }

          Image {
            id: orbImage
            anchors.centerIn: parent
            width: 42; height: 42
            source: Qt.resolvedUrl("assets/xring_mark.png")
            sourceSize.width: 126; sourceSize.height: 126
            fillMode: Image.PreserveAspectFit
            smooth: true
            mipmap: true
            opacity: root.failed ? 0.60 : (root.asking ? 0.75 : 1.0)
            Behavior on opacity { NumberAnimation { duration: 140 } }
          }

          // Sweeping light while thinking/acting
          Rectangle {
            visible: root.thinking || root.acting
            anchors.centerIn: parent
            width: 40; height: 40; radius: 20
            clip: true
            color: "transparent"
            Rectangle {
              width: 16; height: 58; y: -8; rotation: 25
              gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: "transparent" }
                GradientStop { position: 0.5; color: Qt.rgba(1, 1, 1, 0.58) }
                GradientStop { position: 1.0; color: "transparent" }
              }
              SequentialAnimation on x {
                running: root.thinking || root.acting
                loops: Animation.Infinite
                NumberAnimation { from: -22; to: 52; duration: 1200; easing.type: Easing.InOutSine }
                PauseAnimation { duration: 200 }
              }
            }
          }

          // Status badge
          Rectangle {
            visible: (root.done && root.answerText.length > 0) || root.failed || root.asking
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            width: 16; height: 16; radius: 8
            color: root.failed ? "#e53935" : (root.asking ? "#ffb020" : "#22b06b")
            border.width: 1.5
            border.color: "#ffffff"
            Text {
              anchors.centerIn: parent
              text: root.failed ? "!" : (root.asking ? "?" : "✓")
              color: root.asking ? "#241800" : "#ffffff"
              font.pixelSize: 9
              font.bold: true
            }
          }

          MouseArea {
            id: orbArea
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
              if (root.inputOpen) root.closeInput()
              else if (root.voiceOn) root.stopTask()
              else root.openTextInput()
            }
          }
        }

        // Status pill (when not typing)
        Rectangle {
          id: statusPill
          visible: root.showPillStatus
          width: Math.min(root.statusPillW, Math.max(120, rowItem.width - 52))
          height: 38
          radius: 19
          anchors.verticalCenter: parent.verticalCenter
          color: Qt.rgba(0.11, 0.125, 0.175, 0.94)
          border.width: 1
          border.color: root.asking
            ? Qt.rgba(1.0, 0.69, 0.125, 0.75)
            : (root.failed ? Qt.rgba(0.90, 0.22, 0.22, 0.72)
              : (root.done ? Qt.rgba(0.13, 0.69, 0.42, 0.55)
                : (root.voiceOn || root.busy ? Qt.rgba(0.30, 0.62, 1.0, 0.65) : Qt.rgba(1, 1, 1, 0.16))))

          Row {
            anchors.left: parent.left
            anchors.leftMargin: 13
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 7

            Rectangle {
              width: 6; height: 6; radius: 3
              anchors.verticalCenter: parent.verticalCenter
              color: root.failed ? "#e53935" : (root.asking ? "#ffb020" : (root.done ? "#22b06b" : "#4db4ff"))
            }

            Text {
              width: Math.max(40, parent.width - ((root.busy || root.voiceOn) && !root.asking ? 26 : 0) - 14)
              text: {
                if (root.asking) return "等待确认"
                if (root.failed) return "未完成 · " + root.titleText
                if (root.done && root.answerText.length > 0) return "完成"
                var t = root.titleText
                if (!t || t === "XRING Dive" || t === "MiPad Omarchy Dive") {
                  if (root.voiceOn) return "正在聆听…"
                  if (root.thinking) return "思考中…"
                  if (root.acting) return "执行中…"
                  t = "XRING Dive"
                }
                return t
              }
              elide: Text.ElideRight
              color: "#f3f6fc"
              font.family: Style.font.family
              font.pixelSize: 12
              font.weight: Font.DemiBold
              anchors.verticalCenter: parent.verticalCenter
            }

            Rectangle {
              id: stopBtn
              visible: (root.busy || root.voiceOn) && !root.asking
              width: 20; height: 20; radius: 10
              anchors.verticalCenter: parent.verticalCenter
              color: stopPillArea.pressed ? "#d92d2d" : Qt.rgba(1, 1, 1, 0.13)
              Rectangle {
                anchors.centerIn: parent
                width: 6; height: 6; radius: 1.5
                color: "#ffffff"
              }
              MouseArea {
                id: stopPillArea
                anchors.fill: parent
                anchors.margins: -6
                cursorShape: Qt.PointingHandCursor
                onClicked: root.stopTask()
              }
            }
          }

          MouseArea {
            anchors.fill: parent
            anchors.rightMargin: (root.busy || root.voiceOn) && !root.asking ? 26 : 0
            cursorShape: Qt.PointingHandCursor
            onClicked: {
              if (root.asking) return
              root.openTextInput()
            }
          }
        }

        // Input pill (when typing)
        Rectangle {
          id: inputPill
          visible: root.inputOpen
          width: Math.min(root.pillW, Math.max(260, rowItem.width - 52))
          height: 42
          radius: 21
          anchors.verticalCenter: parent.verticalCenter
          color: Qt.rgba(0.11, 0.125, 0.175, 0.95)
          border.width: 1
          border.color: textField.activeFocus ? Qt.rgba(0.30, 0.62, 1.0, 0.86) : Qt.rgba(1, 1, 1, 0.18)

          Row {
            anchors.fill: parent
            anchors.leftMargin: 15
            anchors.rightMargin: 4
            spacing: 3

            TextField {
              id: textField
              width: parent.width - 74
              height: 42
              focus: root.inputOpen
              verticalAlignment: TextInput.AlignVCenter
              color: "#f4f6fb"
              placeholderText: "控制电脑，输入指令…"
              placeholderTextColor: Qt.rgba(1, 1, 1, 0.48)
              font.family: Style.font.family
              font.pixelSize: 13
              background: null
              selectByMouse: true
              onTextChanged: root.draftText = text
              onActiveFocusChanged: if (activeFocus) root.focusSeen = true
              onAccepted: root.submit()
              Keys.onEscapePressed: {
                root.closeInput()
              }
            }

            // Mic button
            Rectangle {
              width: 32; height: 32; radius: 16
              anchors.verticalCenter: parent.verticalCenter
              color: root.voiceOn ? "#3a8bff" : (micArea.pressed ? Qt.rgba(1, 1, 1, 0.18) : Qt.rgba(1, 1, 1, 0.05))
              Canvas {
                anchors.centerIn: parent
                width: 18; height: 18
                property bool on: root.voiceOn
                onOnChanged: requestPaint()
                onPaint: {
                  var ctx = getContext("2d")
                  ctx.clearRect(0, 0, width, height)
                  ctx.strokeStyle = root.voiceOn ? "#ffffff" : "#cdd6e8"
                  ctx.lineWidth = 1.6
                  ctx.lineCap = "round"; ctx.lineJoin = "round"
                  // capsule
                  ctx.beginPath()
                  ctx.moveTo(6.4, 6.2)
                  ctx.lineTo(6.4, 4.4)
                  ctx.quadraticCurveTo(6.4, 2.0, 9.0, 2.0)
                  ctx.quadraticCurveTo(11.6, 2.0, 11.6, 4.4)
                  ctx.lineTo(11.6, 8.2)
                  ctx.quadraticCurveTo(11.6, 10.6, 9.0, 10.6)
                  ctx.quadraticCurveTo(6.4, 10.6, 6.4, 8.2)
                  ctx.closePath()
                  ctx.stroke()
                  // cradle + stem
                  ctx.beginPath()
                  ctx.arc(9.0, 8.4, 5.4, 0.18, Math.PI - 0.18)
                  ctx.stroke()
                  ctx.beginPath()
                  ctx.moveTo(9.0, 14.0); ctx.lineTo(9.0, 16.2)
                  ctx.moveTo(6.2, 16.2); ctx.lineTo(11.8, 16.2)
                  ctx.stroke()
                }
              }
              MouseArea {
                id: micArea
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: {
                  if (textField.text.trim().length > 0) root.submit()
                  else root.requestVoice()
                }
              }
            }

            // Send button
            Rectangle {
              width: 32; height: 32; radius: 16
              anchors.verticalCenter: parent.verticalCenter
              visible: textField.text.trim().length > 0
              color: sendArea.pressed ? "#2765bf" : "#2f7cf6"
              Canvas {
                anchors.fill: parent
                onPaint: {
                  var ctx = getContext("2d")
                  ctx.clearRect(0, 0, width, height)
                  ctx.strokeStyle = "#ffffff"; ctx.lineWidth = 1.9; ctx.lineCap = "round"; ctx.lineJoin = "round"
                  ctx.beginPath()
                  ctx.moveTo(16, 22); ctx.lineTo(16, 10)
                  ctx.moveTo(11, 14); ctx.lineTo(16, 9); ctx.lineTo(21, 14)
                  ctx.stroke()
                }
              }
              MouseArea {
                id: sendArea
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.submit()
              }
            }

            // Close input button
            Item {
              width: 32; height: 32
              visible: textField.text.trim().length === 0
              Canvas {
                anchors.fill: parent
                onPaint: {
                  var ctx = getContext("2d")
                  ctx.clearRect(0, 0, width, height)
                  ctx.strokeStyle = "#9eabc2"; ctx.lineWidth = 1.7; ctx.lineCap = "round"
                  ctx.beginPath()
                  ctx.moveTo(12, 12); ctx.lineTo(20, 20)
                  ctx.moveTo(20, 12); ctx.lineTo(12, 20)
                  ctx.stroke()
                }
              }
              MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.closeInput()
              }
            }
          }
        }
      }

      // Hint / transcript strip
      Rectangle {
        id: hintBox
        visible: root.showHint
        anchors.horizontalCenter: parent.horizontalCenter
        y: 50
        width: Math.min(340, root.answerW)
        height: root.hintH
        radius: 12
        color: Qt.rgba(0.055, 0.060, 0.085, 0.90)
        border.width: 1
        border.color: Qt.rgba(1, 1, 1, 0.09)
        Text {
          id: hintTxt
          anchors.left: parent.left
          anchors.right: parent.right
          anchors.verticalCenter: parent.verticalCenter
          anchors.leftMargin: 12
          anchors.rightMargin: 12
          text: root.transcriptText.length > 0 && root.voiceOn ? "🎙 " + root.transcriptText : root.detailText
          color: root.voiceOn ? "#cfe6ff" : "#b5c0d6"
          font.family: Style.font.family
          font.pixelSize: 11
          elide: Text.ElideRight
          wrapMode: Text.Wrap
          maximumLineCount: 1
        }
      }

      // Answer bubble
      Rectangle {
        id: answerCard
        visible: root.showAnswer
        anchors.horizontalCenter: parent.horizontalCenter
        y: 52
        width: root.answerW
        height: root.answerH
        radius: 17
        color: Qt.rgba(0.055, 0.060, 0.085, 0.95)
        border.width: 1
        border.color: root.failed ? Qt.rgba(0.90, 0.22, 0.22, 0.60) : Qt.rgba(1, 1, 1, 0.11)

        Column {
          id: ansCol
          anchors.left: parent.left
          anchors.right: parent.right
          anchors.top: parent.top
          anchors.leftMargin: 15
          anchors.rightMargin: 13
          anchors.topMargin: 10
          spacing: 7

          Text {
            width: parent.width
            text: root.answerText
            color: root.failed ? "#ffb4b0" : "#f2f5fb"
            font.family: Style.font.family
            font.pixelSize: 13
            lineHeight: 1.3
            wrapMode: Text.Wrap
            maximumLineCount: 5
            elide: Text.ElideRight
          }

          Row {
            width: parent.width
            spacing: 7
            Text {
              width: Math.max(56, parent.width - 122)
              text: {
                var parts = []
                if (root.modelName.length) {
                  var m = root.modelName.replace("opencode-go/", "").replace("opencode/", "")
                  parts.push(m)
                }
                if (root.elapsedMs > 0) parts.push((root.elapsedMs / 1000.0).toFixed(2) + "s")
                return parts.join(" · ")
              }
              color: "#8290aa"
              font.family: Style.font.family
              font.pixelSize: 10
              elide: Text.ElideRight
              anchors.verticalCenter: parent.verticalCenter
            }
            Rectangle {
              width: 54; height: 22; radius: 11
              color: replayArea.pressed ? Qt.rgba(0.30, 0.62, 1.0, 0.35) : Qt.rgba(1, 1, 1, 0.09)
              Text {
                anchors.centerIn: parent
                text: "重播"
                color: "#cde4ff"
                font.family: Style.font.family
                font.pixelSize: 10
              }
              MouseArea {
                id: replayArea
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.replayTTS()
              }
            }
            Rectangle {
              width: 48; height: 22; radius: 11
              color: closeArea.pressed ? Qt.rgba(1, 1, 1, 0.22) : Qt.rgba(1, 1, 1, 0.09)
              Text {
                anchors.centerIn: parent
                text: "关闭"
                color: "#d2daea"
                font.family: Style.font.family
                font.pixelSize: 10
              }
              MouseArea {
                id: closeArea
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.hideAnswer()
              }
            }
          }
        }
      }

      // Confirmation card (Skydive ask card)
      Rectangle {
        id: askCard
        visible: root.asking
        anchors.horizontalCenter: parent.horizontalCenter
        y: 52
        width: root.askW
        height: 118
        radius: 18
        color: Qt.rgba(0.11, 0.12, 0.16, 0.96)
        border.width: 1
        border.color: Qt.rgba(1.0, 0.69, 0.125, 0.78)

        Column {
          anchors.fill: parent
          anchors.margins: 12
          spacing: 6
          Text {
            width: parent.width
            text: root.askObj && root.askObj.title ? String(root.askObj.title) : "确认执行此操作？"
            color: "#f4f6fb"
            font.family: Style.font.family
            font.pixelSize: 13
            font.bold: true
            elide: Text.ElideRight
          }
          Text {
            width: parent.width
            text: (root.askObj && root.askObj.detail ? String(root.askObj.detail) : root.detailText)
                  + (root.askLeft > 0 ? " · " + root.askLeft + "s" : "")
            color: "#b5bfd4"
            font.family: Style.font.family
            font.pixelSize: 11
            elide: Text.ElideRight
          }
          Row {
            width: parent.width
            height: 36
            spacing: 8
            Rectangle {
              width: (parent.width - 8) / 2
              height: 36; radius: 18
              color: denyArea.pressed ? Qt.rgba(1, 1, 1, 0.24) : Qt.rgba(1, 1, 1, 0.11)
              border.width: 1
              border.color: Qt.rgba(1, 1, 1, 0.14)
              Text {
                anchors.centerIn: parent
                text: "取消"
                color: "#e6ecf8"
                font.family: Style.font.family
                font.pixelSize: 12
                font.bold: true
              }
              MouseArea {
                id: denyArea
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.denyTask()
              }
            }
            Rectangle {
              width: (parent.width - 8) / 2
              height: 36; radius: 18
              color: approveArea.pressed ? "#085bd0" : "#0a6cf0"
              border.width: 1.5
              border.color: Qt.rgba(0.93, 0.31, 0.31, 0.95)
              Text {
                anchors.centerIn: parent
                text: "确认执行"
                color: "#ffffff"
                font.family: Style.font.family
                font.pixelSize: 12
                font.bold: true
              }
              MouseArea {
                id: approveArea
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: root.approveTask()
              }
            }
          }
        }
      }
    }
  }

  // ---------------------------------------------------- Full-screen click-through marks window
  PanelWindow {
    id: marksWin
    visible: root.markActive
    color: "transparent"
    WlrLayershell.layer: WlrLayer.Overlay
    WlrLayershell.keyboardFocus: WlrKeyboardFocus.None
    WlrLayershell.exclusionMode: ExclusionMode.Ignore
    WlrLayershell.namespace: "o3-dive-marks"
    anchors {
      top: true
      bottom: true
      left: true
      right: true
    }
    mask: Region {}

    Canvas {
      id: markCanvas
      anchors.fill: parent
      opacity: root.concealed ? 0 : 1
      renderStrategy: Canvas.Cooperative
      onPaint: {
        var ctx = getContext("2d")
        ctx.clearRect(0, 0, width, height)
        var m = root.markObj
        if (!m || !root.markActive) return
        var ts = Number(m.ts || 0)
        var age = ts > 0 ? Math.max(0, (Date.now() / 1000) - ts) : 0
        var alpha = age > 1.25 ? Math.max(0, 1 - (age - 1.25) / 0.5) : 1.0
        var w = width, h = height
        var kind = String(m.kind || "click")
        var nx = Math.max(0, Math.min(1000, Number(m.x || 500)))
        var ny = Math.max(0, Math.min(1000, Number(m.y || 500)))
        if (kind === "guide") {
          var cx = nx / 1000 * w
          var cy = ny / 1000 * h
          var bw = Math.max(24, Number(m.w || 80) / 1000 * w)
          var bh = Math.max(18, Number(m.h || 40) / 1000 * h)
          drawSketch(ctx, cx - bw / 2, cy - bh / 2, bw, bh, alpha)
          var label = String(m.label || "")
          if (label.length > 0) {
            ctx.font = "600 13px sans-serif"
            var tw = Math.min(300, ctx.measureText(label).width + 26)
            var lx = Math.max(8, Math.min(w - tw - 8, cx - tw / 2))
            var ly = (cy + bh / 2 + 46 < h) ? (cy + bh / 2 + 14) : Math.max(8, cy - bh / 2 - 42)
            ctx.fillStyle = "rgba(8,9,12," + (0.93 * alpha) + ")"
            roundRect(ctx, lx, ly, tw, 28, 14)
            ctx.fill()
            ctx.fillStyle = "rgba(255,255,255," + alpha + ")"
            ctx.textBaseline = "middle"
            ctx.fillText(label, lx + 13, ly + 14)
          }
          return
        }
        // Pointer mark (click / double / move)
        var px = nx / 1000 * w
        var py = ny / 1000 * h
        var homeX = w / 2, homeY = 42
        var t = Math.min(1, age / 0.24)
        var ease = 1 - Math.pow(1 - t, 3)
        var curX = homeX + (px - homeX) * ease
        var curY = homeY + (py - homeY) * ease
        // Light trail from orb to target (Skydive style)
        if (ease > 0.02) {
          var steps = 16
          for (var k = 0; k < steps; k++) {
            var u = k / steps
            var tx = px + (homeX - px) * u
            var ty = py + (homeY - py) * u
            ctx.fillStyle = "rgba(77,180,255," + ((1 - u) * 0.34 * alpha * ease) + ")"
            ctx.beginPath()
            ctx.arc(tx, ty, Math.max(1.4, 5.0 * (1 - u)), 0, Math.PI * 2)
            ctx.fill()
          }
        }
        // Click ripple
        if (kind === "click" && age < 0.62) {
          var rt = Math.min(1, age / 0.62)
          ctx.strokeStyle = "rgba(229,57,53," + ((1 - rt) * 0.85 * alpha) + ")"
          ctx.lineWidth = 2.4
          ctx.beginPath()
          ctx.arc(px, py, 8 + rt * 22, 0, Math.PI * 2)
          ctx.stroke()
        }
        // Pointer arrow (white-outlined dark arrow; only visibly outbound, then fades back)
        if (ease > 0.15 && (age < 1.35 || kind === "click")) {
          ctx.save()
          ctx.translate(curX, curY)
          ctx.globalAlpha = alpha
          ctx.beginPath()
          ctx.moveTo(0, 0)
          ctx.lineTo(0, 17)
          ctx.lineTo(4.5, 13)
          ctx.lineTo(8.1, 19.6)
          ctx.lineTo(10.9, 18.2)
          ctx.lineTo(7.3, 11.7)
          ctx.lineTo(13, 11.7)
          ctx.closePath()
          ctx.fillStyle = "rgba(8,10,16,0.90)"
          ctx.fill()
          ctx.lineWidth = 1.6
          ctx.strokeStyle = "rgba(255,255,255,0.94)"
          ctx.stroke()
          ctx.restore()
        }
      }

      function drawSketch(ctx, x, y, w, h, alpha) {
        var padX = Math.max(8, Math.min(16, w * 0.09))
        var padY = Math.max(8, Math.min(14, h * 0.16))
        var cx = x + w / 2, cy = y + h / 2
        var rx = w / 2 + padX, ry = h / 2 + padY
        var seed = Math.sin(x * 0.13 + y * 0.29 + w * 0.07 + h * 0.19) * 100
        var p = 2.5
        ctx.lineCap = "round"
        ctx.lineJoin = "round"
        for (var pass = 0; pass < 2; pass++) {
          ctx.beginPath()
          var steps = 72
          for (var i = 0; i <= steps; i++) {
            var u = i / steps
            var a = -0.35 + u * Math.PI * 2 * 1.16
            var ct = Math.cos(a), st = Math.sin(a)
            var bx = Math.sign(ct) * Math.pow(Math.abs(ct), 2 / p) * rx
            var by = Math.sign(st) * Math.pow(Math.abs(st), 2 / p) * ry
            var drift = (u - 0.5) * 2.4
            var norm = Math.max(1, Math.sqrt(bx * bx + by * by))
            var wx = 1.4 * Math.sin(2 * a + seed) + 0.7 * Math.cos(3 * a - seed * 0.7)
            var wy = 1.3 * Math.cos(2 * a - seed * 0.5) + 0.6 * Math.sin(5 * a + seed)
            var x1 = cx + bx + bx / norm * drift + wx
            var y1 = cy + by + by / norm * drift + wy
            if (i === 0) ctx.moveTo(x1, y1)
            else ctx.lineTo(x1, y1)
          }
          ctx.closePath()
          if (pass === 0) {
            ctx.strokeStyle = "rgba(0,0,0," + (0.22 * alpha) + ")"
            ctx.lineWidth = 5
          } else {
            ctx.strokeStyle = "rgba(229,57,53," + (0.95 * alpha) + ")"
            ctx.lineWidth = 3.2
          }
          ctx.stroke()
        }
      }

      function roundRect(ctx, x, y, w, h, r) {
        var rr = Math.min(r, w / 2, h / 2)
        ctx.beginPath()
        ctx.moveTo(x + rr, y)
        ctx.lineTo(x + w - rr, y)
        ctx.quadraticCurveTo(x + w, y, x + w, y + rr)
        ctx.lineTo(x + w, y + h - rr)
        ctx.quadraticCurveTo(x + w, y + h, x + w - rr, y + h)
        ctx.lineTo(x + rr, y + h)
        ctx.quadraticCurveTo(x, y + h, x, y + h - rr)
        ctx.lineTo(x, y + rr)
        ctx.quadraticCurveTo(x, y, x + rr, y)
        ctx.closePath()
      }
    }
  }
}
