import QtQuick
import Quickshell.Io
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.proxy"

  property bool running: false
  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  Process {
    id: probe
    command: ["sh", "-c", "pgrep -x mihomo >/dev/null && echo 1 || echo 0"]
    stdout: SplitParser {
      onRead: data => { root.running = (data.trim() === "1") }
    }
  }

  Timer {
    interval: 4000
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: { if (!probe.running) probe.running = true }
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    text: root.running ? "󰒄" : "󰦞"
    active: root.running
    tooltipText: root.running
      ? "Mihomo 运行中 (127.0.0.1:7890)\n左键：打开控制面板 · 右键：停止"
      : "Mihomo 已停止\n左键：打开控制面板 · 右键：启动"
    onPressed: function(btn) {
      if (!root.bar) return
      if (btn === Qt.RightButton) {
        root.bar.run(root.running ? "o3-proxy stop" : "o3-proxy start")
        root.running = !root.running
      } else {
        root.bar.run("chromium http://127.0.0.1:9090/ui/")
      }
    }
  }
}
