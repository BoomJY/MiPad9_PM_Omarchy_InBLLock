import QtQuick
import Quickshell.Io
import qs.Ui

BarWidget {
  id: root
  moduleName: "o3.power"

  property int capacity: -1
  property string status: "Unknown"
  property bool usbOnline: false
  property bool wirelessOnline: false
  property real tempC: 0
  property real batWatts: 0
  property real usbWatts: 0
  property int mahNow: 0
  property int mahFull: 0
  property string health: ""
  property bool showPercent: false

  readonly property bool plugged: usbOnline || wirelessOnline || status === "Charging" || status === "Full"
  readonly property bool charging: plugged && (status === "Charging" || (capacity >= 0 && capacity < 100 && status !== "Discharging"))
  readonly property bool full: plugged && (capacity >= 100 || status === "Full")

  function iconGlyph() {
    if (capacity < 0) return "󰂑"
    if (full) return "󰂅"
    if (charging) {
      if (capacity >= 90) return "󰂋"
      if (capacity >= 80) return "󰂊"
      if (capacity >= 70) return "󰢞"
      if (capacity >= 60) return "󰂉"
      if (capacity >= 50) return "󰢝"
      if (capacity >= 40) return "󰂈"
      if (capacity >= 30) return "󰂇"
      if (capacity >= 20) return "󰂆"
      return "󰢜"
    }
    if (capacity >= 95) return "󰁹"
    if (capacity >= 90) return "󰂂"
    if (capacity >= 80) return "󰂁"
    if (capacity >= 70) return "󰂀"
    if (capacity >= 60) return "󰁿"
    if (capacity >= 50) return "󰁾"
    if (capacity >= 40) return "󰁽"
    if (capacity >= 30) return "󰁼"
    if (capacity >= 20) return "󰁻"
    if (capacity >= 10) return "󰁺"
    return "󰂎"
  }

  function stateLabel() {
    if (full) return "已充满 (插电)"
    if (charging) return "充电中"
    if (plugged) return "外接供电"
    return "放电中"
  }

  function detailLine() {
    var p = plugged && usbWatts > 0.2 ? usbWatts : batWatts
    var parts = []
    if (capacity >= 0) parts.push(capacity + "%")
    parts.push(stateLabel())
    if (p > 0.2) parts.push((plugged ? "输入 " : "功耗 ") + p.toFixed(1) + " W")
    if (tempC > 0) parts.push(tempC.toFixed(1) + " °C")
    if (mahFull > 0) parts.push(mahNow + " / " + mahFull + " mAh")
    if (health !== "") parts.push("健康: " + health)
    return parts.join(" · ")
  }

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  Process {
    id: probe
    command: ["sh", "-c", "cap=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null || echo -1); st=$(cat /sys/class/power_supply/battery/status 2>/dev/null || echo Unknown); uo=$(cat /sys/class/power_supply/usb/online 2>/dev/null || echo 0); wo=$(cat /sys/class/power_supply/wireless/online 2>/dev/null || echo 0); tp=$(cat /sys/class/power_supply/battery/temp 2>/dev/null || echo 0); bv=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null || echo 0); bi=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null || echo 0); uv=$(cat /sys/class/power_supply/usb/voltage_now 2>/dev/null || echo 0); ui=$(cat /sys/class/power_supply/usb/current_now 2>/dev/null || echo 0); cn=$(cat /sys/class/power_supply/battery/charge_counter 2>/dev/null || echo 0); cf=$(cat /sys/class/power_supply/battery/charge_full 2>/dev/null || echo 0); hl=$(cat /sys/class/power_supply/battery/health 2>/dev/null || echo ''); echo \"$cap|$st|$uo|$wo|$tp|$bv|$bi|$uv|$ui|$cn|$cf|$hl\""]
    stdout: SplitParser {
      onRead: data => {
        var f = data.trim().split("|")
        if (f.length < 12) return
        root.capacity = parseInt(f[0], 10)
        if (isNaN(root.capacity)) root.capacity = -1
        root.status = f[1] || "Unknown"
        root.usbOnline = (f[2] === "1")
        root.wirelessOnline = (f[3] === "1")
        var t = parseFloat(f[4])
        root.tempC = isNaN(t) ? 0 : t / 10.0
        var bv = Math.abs(parseFloat(f[5]) || 0)
        var bi = Math.abs(parseFloat(f[6]) || 0)
        root.batWatts = (bv * bi) / 1e12
        var uv = Math.abs(parseFloat(f[7]) || 0)
        var ui = Math.abs(parseFloat(f[8]) || 0)
        root.usbWatts = (uv * ui) / 1e12
        root.mahNow = Math.round((parseFloat(f[9]) || 0) / 1000.0)
        root.mahFull = Math.round((parseFloat(f[10]) || 0) / 1000.0)
        root.health = f[11] || ""
      }
    }
  }

  Timer {
    interval: 3000
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: {
      if (!probe.running) probe.running = true
    }
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    text: root.showPercent && root.capacity >= 0
      ? (root.iconGlyph() + " " + root.capacity + "%")
      : root.iconGlyph()
    active: root.charging || (root.capacity >= 0 && root.capacity <= 15 && !root.plugged)
    tooltipText: root.detailLine() + "\n左键：切换百分比显示 · 右键：弹出详情"
    onPressed: function(btn) {
      if (btn === Qt.RightButton) {
        if (root.bar) {
          var msg = root.detailLine().replace(/'/g, "")
          root.bar.run("notify-send -t 4000 '电池状态 (sysfs)' '" + msg + "'")
        }
      } else {
        root.showPercent = !root.showPercent
      }
    }
  }
}
