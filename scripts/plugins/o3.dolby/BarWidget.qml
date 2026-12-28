import QtQuick
import QtQuick.Controls
import Quickshell
import Quickshell.Io
import qs.Commons
import qs.Commons as Commons
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.dolby"

  readonly property color foreground: bar ? bar.foreground : Commons.Color.popups.text
  readonly property color dim: Qt.darker(foreground, 1.45)
  readonly property color accent: Commons.Color.accent
  readonly property string fontFamily: bar ? bar.fontFamily : Style.font.family

  property bool opened: false
  property bool dolbyEnabled: true
  property bool levelerEnabled: false
  property real gainDb: 0.0
  property string preset: "flat"
  property var bands: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
  readonly property var bandLabels: ["31", "62", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"]
  readonly property var presetList: [
    { id: "flat",   label: "原厂直出" },
    { id: "bass",   label: "低音增强" },
    { id: "vocal",  label: "人声清晰" },
    { id: "cinema", label: "影院沉浸" },
    { id: "night",  label: "深夜柔和" },
    { id: "rock",   label: "摇滚现场" }
  ]

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  function open() {
    if (root.bar) root.bar.activePopout = root
    root.opened = true
    refreshState()
  }

  function close() {
    root.opened = false
    if (root.bar && root.bar.activePopout === root) root.bar.activePopout = null
  }

  function toggle() {
    root.opened ? root.close() : root.open()
  }

  function applyStateJson(text) {
    try {
      var data = JSON.parse(String(text || "").trim())
      if (!data || data.error) return
      root.dolbyEnabled = !!data.dolby
      root.levelerEnabled = !!data.leveler
      root.gainDb = Number(data.gain || 0)
      root.preset = String(data.preset || "flat")
      if (data.bands && data.bands.length === 10) {
        var next = []
        for (var i = 0; i < 10; i++) next.push(Number(data.bands[i]))
        root.bands = next
      }
    } catch (e) {}
  }

  function refreshState() {
    if (getProc.running) return
    getProc.buf = ""
    getProc.running = true
  }

  function sendSet() {
    var bstr = []
    for (var i = 0; i < 10; i++) bstr.push(Number(root.bands[i] || 0).toFixed(1))
    setProc.command = [
      "/usr/local/bin/o3-dolby", "set",
      "dolby=" + (root.dolbyEnabled ? "1" : "0"),
      "leveler=" + (root.levelerEnabled ? "1" : "0"),
      "gain=" + Number(root.gainDb).toFixed(1),
      "preset=" + root.preset,
      "bands=" + bstr.join(",")
    ]
    setProc.buf = ""
    setProc.running = false
    setProc.running = true
  }

  function applyPreset(pid) {
    presetProc.command = ["/usr/local/bin/o3-dolby", "preset", pid]
    presetProc.buf = ""
    presetProc.running = false
    presetProc.running = true
  }

  function resetAll() {
    presetProc.command = ["/usr/local/bin/o3-dolby", "reset"]
    presetProc.buf = ""
    presetProc.running = false
    presetProc.running = true
  }

  function setBand(index, val) {
    var v = Math.round(val * 2) / 2
    if (v < -12) v = -12
    if (v > 12) v = 12
    var next = root.bands.slice()
    next[index] = v
    root.bands = next
    root.preset = "custom"
    debounceTimer.restart()
  }

  Timer {
    id: debounceTimer
    interval: 45
    repeat: false
    onTriggered: root.sendSet()
  }

  Process {
    id: getProc
    property string buf: ""
    command: ["/usr/local/bin/o3-dolby", "get"]
    stdout: SplitParser { onRead: data => getProc.buf += data }
    onExited: root.applyStateJson(getProc.buf)
  }

  Process {
    id: setProc
    property string buf: ""
    stdout: SplitParser { onRead: data => setProc.buf += data }
    onExited: root.applyStateJson(setProc.buf)
  }

  Process {
    id: presetProc
    property string buf: ""
    stdout: SplitParser { onRead: data => presetProc.buf += data }
    onExited: root.applyStateJson(presetProc.buf)
  }

  Component.onCompleted: refreshState()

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
    id: eqIconComponent
    Canvas {
      width: 24
      height: 24
      antialiasing: true
      readonly property color fgColor: (button.active && button.useActiveColor) || root.dolbyEnabled ? button.foreground : root.dim
      onFgColorChanged: requestPaint()
      Component.onCompleted: requestPaint()
      onPaint: {
        var ctx = getContext("2d")
        ctx.clearRect(0, 0, width, height)
        var c = String(fgColor)
        ctx.strokeStyle = c
        ctx.fillStyle = c
        ctx.lineWidth = 2.0
        ctx.lineCap = "round"
        // 3 vertical equalizer sliders
        var xs = [5.5, 12.0, 18.5]
        var ks = [9.0, 15.0, 11.0]
        for (var i = 0; i < 3; i++) {
          ctx.beginPath()
          ctx.moveTo(xs[i], 4.5)
          ctx.lineTo(xs[i], 19.5)
          ctx.stroke()
          ctx.beginPath()
          ctx.arc(xs[i], ks[i], 2.2, 0, Math.PI * 2)
          ctx.fill()
        }
      }
    }
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    iconComponent: eqIconComponent
    active: root.opened
    tooltipText: (root.dolbyEnabled ? "Dolby Atmos 已开启" : "Dolby Atmos 已关闭") + " · 点击调节 10 段均衡器"
    onPressed: function(btn) {
      if (btn === Qt.LeftButton) root.toggle()
    }
  }

  PopupCard {
    id: card
    anchorItem: button
    bar: root.bar
    owner: root
    open: root.opened
    contentWidth: card.fittedContentWidth(Style.space(380))
    contentHeight: card.fittedContentHeight(contentColumn.implicitHeight)

    Column {
      id: contentColumn
      width: parent.width
      spacing: Style.space(12)

      // Header row
      Row {
        width: parent.width
        spacing: Style.space(8)
        Column {
          width: parent.width - resetBtn.width - Style.space(8)
          spacing: Style.space(2)
          Text {
            text: "Dolby Atmos & 均衡器"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size + 1)
            font.weight: Font.DemiBold
          }
          Text {
            text: root.dolbyEnabled
              ? ("DAX3 8扬声器原厂调音 · " + (root.levelerEnabled ? "响度增强开" : "柔和线性音量"))
              : "直通模式 (Dolby 已旁路)"
            color: root.dim
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 2)
          }
        }
        Rectangle {
          id: resetBtn
          width: resetLbl.implicitWidth + Style.space(16)
          height: Style.space(26)
          radius: Style.space(6)
          color: resetArea.containsMouse ? Qt.rgba(1, 1, 1, 0.14) : Qt.rgba(1, 1, 1, 0.07)
          anchors.verticalCenter: parent.verticalCenter
          Text {
            id: resetLbl
            anchors.centerIn: parent
            text: "重置"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 2)
          }
          MouseArea {
            id: resetArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.resetAll()
          }
        }
      }

      // Quick toggles row: Dolby Atmos + Volume Leveler
      Row {
        width: parent.width
        spacing: Style.space(8)

        Rectangle {
          width: (parent.width - Style.space(8)) / 2
          height: Style.space(32)
          radius: Style.space(8)
          color: root.dolbyEnabled ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.24) : Qt.rgba(1, 1, 1, 0.06)
          border.width: 1
          border.color: root.dolbyEnabled ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)
          Text {
            anchors.centerIn: parent
            text: root.dolbyEnabled ? "● 杜比全景声 开" : "○ 杜比全景声 关"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 1)
            font.weight: root.dolbyEnabled ? Font.Medium : Font.Normal
          }
          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
              root.dolbyEnabled = !root.dolbyEnabled
              root.sendSet()
            }
          }
        }

        Rectangle {
          width: (parent.width - Style.space(8)) / 2
          height: Style.space(32)
          radius: Style.space(8)
          color: root.levelerEnabled ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.24) : Qt.rgba(1, 1, 1, 0.06)
          border.width: 1
          border.color: root.levelerEnabled ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.10)
          Text {
            anchors.centerIn: parent
            text: root.levelerEnabled ? "● 响度自动增益 开" : "○ 低音量柔和模式"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 1)
            font.weight: root.levelerEnabled ? Font.Medium : Font.Normal
          }
          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
              root.levelerEnabled = !root.levelerEnabled
              root.sendSet()
            }
          }
        }
      }

      // Preset pills (2 rows x 3)
      Grid {
        width: parent.width
        columns: 3
        spacing: Style.space(6)
        Repeater {
          model: root.presetList
          Rectangle {
            readonly property bool selected: root.preset === modelData.id
            width: (contentColumn.width - Style.space(12)) / 3
            height: Style.space(28)
            radius: Style.space(6)
            color: selected ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.25) : Qt.rgba(1, 1, 1, 0.06)
            border.width: 1
            border.color: selected ? Qt.rgba(root.accent.r, root.accent.g, root.accent.b, 0.65) : Qt.rgba(1, 1, 1, 0.08)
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
              onClicked: root.applyPreset(modelData.id)
            }
          }
        }
      }

      // 10-Band Vertical Graphic EQ
      Row {
        id: eqRow
        width: parent.width
        height: Style.space(156)
        spacing: Style.space(2)

        Repeater {
          model: 10
          Item {
            id: bandCol
            readonly property int bandIdx: index
            readonly property real bandVal: Number(root.bands[index] || 0)
            width: (eqRow.width - Style.space(18)) / 10
            height: eqRow.height

            Text {
              id: valTxt
              anchors.top: parent.top
              anchors.horizontalCenter: parent.horizontalCenter
              text: (bandCol.bandVal > 0 ? "+" : "") + bandCol.bandVal.toFixed(0)
              color: Math.abs(bandCol.bandVal) > 0.1 ? root.foreground : root.dim
              font.family: root.fontFamily
              font.pixelSize: Math.max(9, Math.round(Style.font.size - 4))
            }

            // Vertical track + interactive drag area
            Item {
              id: trackBox
              anchors.top: valTxt.bottom
              anchors.bottom: freqTxt.top
              anchors.topMargin: Style.space(4)
              anchors.bottomMargin: Style.space(4)
              anchors.horizontalCenter: parent.horizontalCenter
              width: parent.width

              // Center 0dB tick
              Rectangle {
                anchors.centerIn: parent
                width: Style.space(10)
                height: 1
                color: Qt.rgba(1, 1, 1, 0.20)
              }

              // Background rail
              Rectangle {
                id: rail
                anchors.horizontalCenter: parent.horizontalCenter
                y: Style.space(4)
                width: Style.space(4)
                height: Math.max(20, parent.height - Style.space(8))
                radius: width / 2
                color: Qt.rgba(1, 1, 1, 0.14)

                // Active fill from 0dB center
                Rectangle {
                  readonly property real norm: (12.0 - bandCol.bandVal) / 24.0
                  readonly property real midY: rail.height / 2
                  readonly property real knobY: norm * rail.height
                  anchors.horizontalCenter: parent.horizontalCenter
                  width: parent.width
                  y: Math.min(midY, knobY)
                  height: Math.abs(knobY - midY)
                  radius: width / 2
                  color: root.accent
                }

                // Thumb dot
                Rectangle {
                  readonly property real norm: (12.0 - bandCol.bandVal) / 24.0
                  anchors.horizontalCenter: parent.horizontalCenter
                  y: norm * rail.height - height / 2
                  width: Style.space(11)
                  height: Style.space(11)
                  radius: width / 2
                  color: root.foreground
                  border.width: 1.5
                  border.color: root.accent
                }
              }

              MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                function updateFromY(my) {
                  var rel = (my - rail.y) / Math.max(1, rail.height)
                  if (rel < 0) rel = 0
                  if (rel > 1) rel = 1
                  var db = 12.0 - rel * 24.0
                  root.setBand(bandCol.bandIdx, db)
                }
                onPressed: function(mouse) { updateFromY(mouse.y) }
                onPositionChanged: function(mouse) { if (pressed) updateFromY(mouse.y) }
                onDoubleClicked: root.setBand(bandCol.bandIdx, 0)
              }
            }

            Text {
              id: freqTxt
              anchors.bottom: parent.bottom
              anchors.horizontalCenter: parent.horizontalCenter
              text: root.bandLabels[index]
              color: root.dim
              font.family: root.fontFamily
              font.pixelSize: Math.max(9, Math.round(Style.font.size - 4))
            }
          }
        }
      }

      // Master Output Trim (-12dB .. +6dB)
      Column {
        width: parent.width
        spacing: Style.space(4)
        Row {
          width: parent.width
          Text {
            text: "输出增益微调"
            color: root.dim
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 2)
            width: parent.width - gainValLbl.implicitWidth
          }
          Text {
            id: gainValLbl
            text: (root.gainDb > 0 ? "+" : "") + root.gainDb.toFixed(1) + " dB"
            color: root.foreground
            font.family: root.fontFamily
            font.pixelSize: Math.round(Style.font.size - 2)
          }
        }
        Item {
          id: gainBox
          width: parent.width
          height: Style.space(20)
          Rectangle {
            id: gainRail
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width
            height: Style.space(4)
            radius: height / 2
            color: Qt.rgba(1, 1, 1, 0.14)
            Rectangle {
              readonly property real norm: (root.gainDb + 12.0) / 18.0
              width: Math.max(0, Math.min(1, norm)) * parent.width
              height: parent.height
              radius: height / 2
              color: root.accent
            }
            Rectangle {
              readonly property real norm: (root.gainDb + 12.0) / 18.0
              anchors.verticalCenter: parent.verticalCenter
              x: Math.max(0, Math.min(1, norm)) * parent.width - width / 2
              width: Style.space(12)
              height: Style.space(12)
              radius: width / 2
              color: root.foreground
              border.width: 1.5
              border.color: root.accent
            }
          }
          MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            function updateGain(mx) {
              var rel = mx / Math.max(1, gainBox.width)
              if (rel < 0) rel = 0
              if (rel > 1) rel = 1
              root.gainDb = Math.round((-12.0 + rel * 18.0) * 2) / 2
              debounceTimer.restart()
            }
            onPressed: function(mouse) { updateGain(mouse.x) }
            onPositionChanged: function(mouse) { if (pressed) updateGain(mouse.x) }
            onDoubleClicked: { root.gainDb = 0.0; root.sendSet() }
          }
        }
      }
    }
  }
}
