import QtQuick
import Quickshell.Io
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.android"

  property bool armed: false

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  Timer {
    id: disarmTimer
    interval: 4000
    repeat: false
    onTriggered: root.armed = false
  }

  Process {
    id: exitProc
    command: ["/usr/local/bin/o3-exit"]
  }

  Process {
    id: notifyProc
    command: ["notify-send", "-t", "3000", "切回 HyperOS", "再点一次顶栏「再点确认」即可退出 Omarchy"]
  }

  Component {
    id: miIconComponent
    Canvas {
      id: miCanvas
      width: 24
      height: 24
      antialiasing: true
      readonly property color fgColor: button.active && button.useActiveColor ? button.activeColor : button.foreground
      onFgColorChanged: requestPaint()
      Component.onCompleted: requestPaint()
      onPaint: {
        var ctx = getContext("2d")
        ctx.clearRect(0, 0, width, height)
        var c = String(fgColor)
        ctx.strokeStyle = c
        ctx.fillStyle = c
        // Xiaomi squircle (超椭圆圆角外框)
        var x = 2.0, y = 2.0, w = 20.0, h = 20.0, r = 6.2
        ctx.lineWidth = 1.85
        ctx.beginPath()
        ctx.moveTo(x + r, y)
        ctx.lineTo(x + w - r, y)
        ctx.quadraticCurveTo(x + w, y, x + w, y + r)
        ctx.lineTo(x + w, y + h - r)
        ctx.quadraticCurveTo(x + w, y + h, x + w - r, y + h)
        ctx.lineTo(x + r, y + h)
        ctx.quadraticCurveTo(x, y + h, x, y + h - r)
        ctx.lineTo(x, y + r)
        ctx.quadraticCurveTo(x, y, x + r, y)
        ctx.closePath()
        ctx.stroke()

        // Classic Xiaomi "mi" monogram inside squircle
        // 'm' outer arch: left vertical + top-right curve + right vertical
        ctx.lineWidth = 1.8
        ctx.lineCap = "round"
        ctx.lineJoin = "round"
        ctx.beginPath()
        ctx.moveTo(6.3, 15.8)
        ctx.lineTo(6.3, 8.6)
        ctx.lineTo(11.3, 8.6)
        ctx.quadraticCurveTo(13.4, 8.6, 13.4, 10.7)
        ctx.lineTo(13.4, 15.8)
        ctx.stroke()
        // 'm' inner leg
        ctx.beginPath()
        ctx.moveTo(9.85, 15.8)
        ctx.lineTo(9.85, 11.4)
        ctx.stroke()
        // 'i' vertical bar
        ctx.beginPath()
        ctx.moveTo(16.9, 15.8)
        ctx.lineTo(16.9, 8.6)
        ctx.stroke()
      }
    }
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    iconComponent: miIconComponent
    labelText: root.armed ? "再点确认" : "HyperOS"
    active: root.armed
    tooltipText: root.armed
      ? "再次点击切回 HyperOS（4秒内有效）"
      : "切回 HyperOS（需二次确认）\n点击一次进入确认状态，再点退出 Omarchy"
    onPressed: function(btn) {
      if (!root.armed) {
        root.armed = true
        disarmTimer.restart()
        notifyProc.running = false
        notifyProc.running = true
      } else {
        disarmTimer.stop()
        root.armed = false
        exitProc.running = false
        exitProc.running = true
      }
    }
  }
}
