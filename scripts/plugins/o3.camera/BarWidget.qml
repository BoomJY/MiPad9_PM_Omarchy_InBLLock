import QtQuick
import Quickshell.Io
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.camera"

  property bool ready: false
  property bool streaming: false
  property string resText: "1920x1080"
  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  Process {
    id: probe
    command: ["sh", "-c", "r=$(awk '{print $2\"x\"$3}' /run/o3-cam/camera_id 2>/dev/null || echo 1920x1080); p=0; s=0; pgrep -f '[o]3-pw-camera' >/dev/null && p=1; pw-cli ls Node 2>/dev/null | grep -q 'o3_camera' && p=1; [ -S /run/o3-cam/cam.sock ] || p=0; tail -n 1 /run/o3-logs/cam-bridge.log 2>/dev/null | grep -q 'streaming' && s=1; echo \"$p $s $r\""]
    stdout: SplitParser {
      onRead: data => {
        var parts = data.trim().split(" ")
        if (parts.length >= 3) {
          root.ready = (parts[0] === "1")
          root.streaming = (parts[1] === "1")
          root.resText = parts[2]
        }
      }
    }
  }

  Timer {
    interval: 3000
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: { if (!probe.running) probe.running = true }
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    text: root.ready ? "󰄀" : "󰄁"
    active: root.streaming
    tooltipText: root.streaming
      ? "前置摄像头使用中 (" + root.resText + " NV12)"
      : (root.ready ? "前置摄像头就绪 (" + root.resText + " · 按需开启)\n右击：重启视频节点" : "摄像头未就绪\n右击：重启视频节点")
    onPressed: function(btn) {
      if (!root.bar) return
      if (btn === Qt.RightButton) {
        root.bar.run("bash -c 'pkill -f \"[o]3-pw-camera\" 2>/dev/null; sleep 0.3; read -r _ w h < /run/o3-cam/camera_id 2>/dev/null || { w=1920; h=1080; }; nohup /usr/local/bin/o3-pw-camera /run/o3-cam/cam.sock $w $h 30 >/run/o3-logs/pw-camera.log 2>&1 </dev/null &'")
      } else {
        root.bar.run("notify-send -t 3000 'O3 摄像头' '" + (root.streaming ? "使用中 · " : (root.ready ? "就绪（按需开启）· " : "未就绪 · ")) + root.resText + " NV12 (pw-v4l2)'")
      }
    }
  }
}
