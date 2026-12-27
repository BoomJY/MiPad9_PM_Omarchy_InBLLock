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
    command: ["notify-send", "-t", "3000", "切回 Android", "再点一次顶栏「再点确认」即可退出 Omarchy"]
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    text: "󰀲"
    labelText: root.armed ? "再点确认" : "Android"
    active: root.armed
    tooltipText: root.armed
      ? "再次点击切回 Android（4秒内有效）"
      : "切回 Android（需二次确认）\n点击一次进入确认状态，再点退出 Omarchy"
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
