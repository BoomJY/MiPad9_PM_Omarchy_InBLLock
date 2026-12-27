import QtQuick
import Quickshell.Io
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.android"

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  Process {
    id: exitProc
    command: ["/usr/local/bin/o3-exit"]
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    text: "󰀲"
    labelText: "Android"
    active: false
    tooltipText: "切回 Android（一键切换）\n点击退出 Omarchy 桌面并恢复 Android"
    onPressed: function(btn) {
      exitProc.running = false
      exitProc.running = true
    }
  }
}
