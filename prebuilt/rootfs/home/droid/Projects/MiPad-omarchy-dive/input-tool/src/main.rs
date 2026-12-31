mod keymap;
mod keys;

use keymap::{Keymap, Stroke};
use std::fs::File;
use std::io::{Read, Write};
use std::os::fd::{AsFd, FromRawFd, OwnedFd};
use std::process::Command;
use std::time::{Duration, Instant};
use wayland_client::{
    globals::{registry_queue_init, GlobalListContents},
    protocol::{
        wl_keyboard, wl_pointer::{Axis, AxisSource, ButtonState}, wl_registry, wl_seat,
    },
    Connection, Dispatch, EventQueue, Proxy, QueueHandle, WEnum,
};
use wayland_protocols::xdg::xdg_output::zv1::client::{
    zxdg_output_manager_v1::ZxdgOutputManagerV1,
    zxdg_output_v1::{self, ZxdgOutputV1},
};
use wayland_protocols_misc::zwp_virtual_keyboard_v1::client::{
    zwp_virtual_keyboard_manager_v1::ZwpVirtualKeyboardManagerV1,
    zwp_virtual_keyboard_v1::ZwpVirtualKeyboardV1,
};
use wayland_protocols_wlr::virtual_pointer::v1::client::{
    zwlr_virtual_pointer_manager_v1::ZwlrVirtualPointerManagerV1,
    zwlr_virtual_pointer_v1::ZwlrVirtualPointerV1,
};

const FINE: f64 = 16.0;
const LEFT_CTRL: u32 = 29;
const LEFT_SHIFT: u32 = 42;
const RIGHT_ALT: u32 = 100;

#[derive(Default, Clone, Copy)]
struct Rect {
    x: f64,
    y: f64,
    w: f64,
    h: f64,
}

#[derive(Default)]
struct State {
    keymap: Option<Keymap>,
    keymap_text: Option<String>,
    has_keyboard: bool,
    outputs: Vec<(wayland_client::protocol::wl_output::WlOutput, Rect)>,
}

struct Link {
    queue: EventQueue<State>,
    state: State,
    seat: wl_seat::WlSeat,
    pointers: ZwlrVirtualPointerManagerV1,
    pointer: ZwlrVirtualPointerV1,
    keyboard: ZwpVirtualKeyboardV1,
    since: Instant,
}

fn modifier(key: u32) -> u32 {
    match key {
        42 | 54 => 1,
        29 | 97 => 1 << 2,
        56 => 1 << 3,
        125 | 126 => 1 << 6,
        100 => 1 << 7,
        _ => 0,
    }
}

fn read_keymap(fd: OwnedFd, size: usize) -> Option<String> {
    let mut file = File::from(fd);
    let mut raw = vec![0u8; size];
    file.read_exact(&mut raw).ok()?;
    let text = String::from_utf8_lossy(&raw).into_owned();
    Some(text.trim_end_matches('\0').to_owned())
}

fn memory(size: usize) -> Result<File, String> {
    unsafe {
        let fd = libc::memfd_create(c"dive-input".as_ptr(), libc::MFD_CLOEXEC);
        if fd < 0 {
            return Err(format!("memfd_create failed: {}", std::io::Error::last_os_error()));
        }
        let file = File::from(OwnedFd::from_raw_fd(fd));
        file.set_len(size as u64).map_err(|e| e.to_string())?;
        Ok(file)
    }
}

fn push_key(keys: &mut Vec<u32>, s: Stroke) {
    for (on, k) in [(s.shift, LEFT_SHIFT), (s.level3, RIGHT_ALT), (true, s.key)] {
        if on && !keys.contains(&k) {
            keys.push(k);
        }
    }
}

impl Link {
    fn connect() -> Result<Self, String> {
        let connection = Connection::connect_to_env().map_err(|e| format!("wayland connect: {e}"))?;
        let (globals, mut queue) = registry_queue_init::<State>(&connection).map_err(|e| e.to_string())?;
        let q = queue.handle();
        let pointers: ZwlrVirtualPointerManagerV1 = globals.bind(&q, 1..=2, ()).map_err(|e| format!("virtual pointer: {e}"))?;
        let keyboards: ZwpVirtualKeyboardManagerV1 = globals.bind(&q, 1..=1, ()).map_err(|e| format!("virtual keyboard: {e}"))?;
        let seat: wl_seat::WlSeat = globals.bind(&q, 1..=5, ()).map_err(|e| format!("seat: {e}"))?;
        let mut state = State::default();

        let places: Option<ZxdgOutputManagerV1> = globals.bind(&q, 1..=3, ()).ok();
        for global in globals.contents().clone_list().iter().filter(|g| g.interface == wayland_client::protocol::wl_output::WlOutput::interface().name) {
            let output: wayland_client::protocol::wl_output::WlOutput = globals.registry().bind(global.name, global.version.min(4), &q, ());
            if let Some(p) = &places {
                p.get_xdg_output(&output, &q, output.clone());
            }
            state.outputs.push((output, Rect::default()));
        }
        queue.roundtrip(&mut state).map_err(|e| e.to_string())?;
        if state.has_keyboard {
            seat.get_keyboard(&q, ());
        }
        for _ in 0..2 {
            queue.roundtrip(&mut state).map_err(|e| e.to_string())?;
        }
        let keyboard = keyboards.create_virtual_keyboard(&seat, &q, ());
        let mut text = state.keymap_text.take().or_else(Keymap::usual).unwrap_or_default();
        state.keymap = Keymap::parse(&text);
        text.push('\0');
        let mut file = memory(text.len())?;
        file.write_all(text.as_bytes()).map_err(|e| e.to_string())?;
        keyboard.keymap(wl_keyboard::KeymapFormat::XkbV1 as u32, file.as_fd(), text.len() as u32);
        queue.roundtrip(&mut state).map_err(|e| e.to_string())?;

        let output = state.outputs.first().map(|(o, _)| o.clone());
        let pointer = if pointers.version() >= 2 {
            pointers.create_virtual_pointer_with_output(Some(&seat), output.as_ref(), &q, ())
        } else {
            pointers.create_virtual_pointer(Some(&seat), &q, ())
        };
        Ok(Self { queue, state, seat: seat.clone(), pointers, pointer, keyboard, since: Instant::now() })
    }

    fn sync(&mut self) -> Result<(), String> {
        self.queue.roundtrip(&mut self.state).map(|_| ()).map_err(|e| e.to_string())
    }

    fn time(&self) -> u32 {
        self.since.elapsed().as_millis() as u32
    }

    fn area(&self) -> Rect {
        let screens: Vec<Rect> = self.state.outputs.iter().map(|(_, r)| *r).filter(|r| r.w > 0.0 && r.h > 0.0).collect();
        if self.pointers.version() >= 2 {
            if let Some(r) = screens.first() {
                return *r;
            }
        }
        let left = screens.iter().map(|r| r.x).fold(f64::MAX, f64::min);
        let top = screens.iter().map(|r| r.y).fold(f64::MAX, f64::min);
        let right = screens.iter().map(|r| r.x + r.w).fold(f64::MIN, f64::max);
        let bottom = screens.iter().map(|r| r.y + r.h).fold(f64::MIN, f64::max);
        Rect { x: left, y: top, w: right - left, h: bottom - top }
    }

    fn move_to(&mut self, nx: f64, ny: f64) -> Result<(), String> {
        let area = self.area();
        let (x, y) = (nx.clamp(0.0, 1000.0) / 1000.0 * area.w, ny.clamp(0.0, 1000.0) / 1000.0 * area.h);
        let (mouse, time) = (&self.pointer, self.time());
        let px = (x.clamp(0.0, area.w) * FINE) as u32;
        let py = (y.clamp(0.0, area.h) * FINE) as u32;
        mouse.motion_absolute(time, px, py, (area.w * FINE) as u32, (area.h * FINE) as u32);
        mouse.frame();
        self.sync()
    }

    fn button(&mut self, code: u32, down: bool) -> Result<(), String> {
        self.pointer.button(self.time(), code, if down { ButtonState::Pressed } else { ButtonState::Released });
        self.pointer.frame();
        self.sync()
    }

    fn scroll(&mut self, dx: i32, dy: i32) -> Result<(), String> {
        let mouse = self.pointer.clone();
        for (axis, raw) in [(Axis::VerticalScroll, dy), (Axis::HorizontalScroll, dx)] {
            let count = raw.clamp(-6, 6);
            let steps = count.unsigned_abs();
            let dir = count.signum();
            for i in 0..steps {
                mouse.axis_source(AxisSource::Wheel);
                mouse.axis_discrete(self.time(), axis, dir as f64 * 15.0, dir);
                mouse.frame();
                self.sync()?;
                if i + 1 < steps {
                    std::thread::sleep(Duration::from_millis(12));
                }
            }
        }
        Ok(())
    }

    fn strike(&mut self, keys: &[u32]) -> Result<(), String> {
        let mut held = 0;
        for &key in keys {
            self.keyboard.key(self.time(), key, 1);
            if modifier(key) != 0 {
                held |= modifier(key);
                self.keyboard.modifiers(held, 0, 0, 0);
            }
        }
        for &key in keys.iter().rev() {
            self.keyboard.key(self.time(), key, 0);
            if modifier(key) != 0 {
                held &= !modifier(key);
                self.keyboard.modifiers(held, 0, 0, 0);
            }
        }
        self.sync()
    }

    fn press_names(&mut self, names: &[String]) -> Result<(), String> {
        let mut all = Vec::new();
        for name in names {
            let mut letters = name.chars();
            let own = match (letters.next(), letters.next()) {
                (Some(letter), None) => self
                    .state
                    .keymap
                    .as_ref()
                    .and_then(|m| m.stroke(letter, 0, true))
                    .map(|s| {
                        let mut v = Vec::new();
                        push_key(&mut v, s);
                        v
                    }),
                _ => None,
            };
            let own = own.or_else(|| keys::evdev_keycode(name).map(|k| vec![k as u32]))
                .ok_or_else(|| format!("unknown key: {name}"))?;
            for key in own {
                all.push(key);
            }
        }
        self.strike(&all)
    }

    fn type_ascii(&mut self, text: &str) -> Result<(), String> {
        for ch in text.chars() {
            if ch == '\n' {
                self.press_names(&["Return".into()])?;
                continue;
            }
            if ch == '\t' {
                self.press_names(&["Tab".into()])?;
                continue;
            }
            let stroke = self.state.keymap.as_ref().and_then(|m| m.stroke(ch, 0, true));
            let Some(s) = stroke else {
                return Err(format!("cannot type char {ch:?}"));
            };
            let mut keys = Vec::new();
            push_key(&mut keys, s);
            self.strike(&keys)?;
            std::thread::sleep(Duration::from_millis(4));
        }
        Ok(())
    }
}

impl Dispatch<wl_registry::WlRegistry, GlobalListContents> for State {
    fn event(_: &mut Self, _: &wl_registry::WlRegistry, _: wl_registry::Event, _: &GlobalListContents, _: &Connection, _: &QueueHandle<Self>) {}
}
impl Dispatch<wl_seat::WlSeat, ()> for State {
    fn event(state: &mut Self, _: &wl_seat::WlSeat, event: wl_seat::Event, _: &(), _: &Connection, _: &QueueHandle<Self>) {
        if let wl_seat::Event::Capabilities { capabilities: WEnum::Value(has) } = event {
            state.has_keyboard = has.contains(wl_seat::Capability::Keyboard);
        }
    }
}
impl Dispatch<wl_keyboard::WlKeyboard, ()> for State {
    fn event(state: &mut Self, _: &wl_keyboard::WlKeyboard, event: wl_keyboard::Event, _: &(), _: &Connection, _: &QueueHandle<Self>) {
        if let (wl_keyboard::Event::Keymap { format: WEnum::Value(wl_keyboard::KeymapFormat::XkbV1), fd, size }, None) = (event, &state.keymap) {
            state.keymap_text = read_keymap(fd, size as usize).or(state.keymap_text.take());
        }
    }
}
type WlOutput = wayland_client::protocol::wl_output::WlOutput;
impl Dispatch<WlOutput, ()> for State {
    fn event(state: &mut Self, output: &WlOutput, event: wayland_client::protocol::wl_output::Event, _: &(), _: &Connection, _: &QueueHandle<Self>) {
        let Some((_, rect)) = state.outputs.iter_mut().find(|(o, _)| o == output) else { return };
        if let wayland_client::protocol::wl_output::Event::Mode { width, height, .. } = event {
            if rect.w == 0.0 { rect.w = width as f64; rect.h = height as f64; }
        }
    }
}
impl Dispatch<ZxdgOutputV1, WlOutput> for State {
    fn event(state: &mut Self, _: &ZxdgOutputV1, event: zxdg_output_v1::Event, output: &WlOutput, _: &Connection, _: &QueueHandle<Self>) {
        let Some((_, rect)) = state.outputs.iter_mut().find(|(o, _)| o == output) else { return };
        match event {
            zxdg_output_v1::Event::LogicalPosition { x, y } => { rect.x = x as f64; rect.y = y as f64; }
            zxdg_output_v1::Event::LogicalSize { width, height } => { rect.w = width as f64; rect.h = height as f64; }
            _ => {}
        }
    }
}
wayland_client::delegate_noop!(State: ignore ZxdgOutputManagerV1);
wayland_client::delegate_noop!(State: ignore ZwlrVirtualPointerManagerV1);
wayland_client::delegate_noop!(State: ignore ZwlrVirtualPointerV1);
wayland_client::delegate_noop!(State: ignore ZwpVirtualKeyboardManagerV1);
wayland_client::delegate_noop!(State: ignore ZwpVirtualKeyboardV1);

fn main() {
    if let Err(e) = run() {
        eprintln!("{e}");
        std::process::exit(1);
    }
}

fn run() -> Result<(), String> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        eprintln!("usage: dive-input <move x y|click x y [left|right|middle]|dblclick x y|scroll dx dy|key k1 k2|type text|cursorpos>");
        std::process::exit(1);
    }
    if args[0] == "cursorpos" {
        if let Ok(o) = Command::new("hyprctl").args(["-j", "cursorpos"]).output() {
            if o.status.success() {
                print!("{}", String::from_utf8_lossy(&o.stdout));
                return Ok(());
            }
        }
    }
    let mut link = match Link::connect() {
        Ok(l) => l,
        Err(e) => { eprintln!("{e}"); std::process::exit(1); }
    };
    let res: Result<(), String> = match args[0].as_str() {
        "move" => {
            let x: f64 = args.get(1).and_then(|s| s.parse().ok()).unwrap_or(500.0);
            let y: f64 = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(500.0);
            link.move_to(x, y)
        }
        "click" | "dblclick" => {
            let x: f64 = args.get(1).and_then(|s| s.parse().ok()).unwrap_or(500.0);
            let y: f64 = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(500.0);
            let btn = match args.get(3).map(|s| s.as_str()).unwrap_or("left") {
                "right" => 273,
                "middle" => 274,
                _ => 272,
            };
            let clicks = if args[0] == "dblclick" { 2 } else { 1 };
            (|| -> Result<(), String> {
                link.move_to(x, y)?;
                std::thread::sleep(Duration::from_millis(40));
                for i in 0..clicks {
                    link.button(btn, true)?;
                    std::thread::sleep(Duration::from_millis(25));
                    link.button(btn, false)?;
                    if i + 1 < clicks {
                        std::thread::sleep(Duration::from_millis(80));
                    }
                }
                Ok(())
            })()
        }
        "scroll" => {
            let dx: i32 = args.get(1).and_then(|s| s.parse().ok()).unwrap_or(0);
            let dy: i32 = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(0);
            link.scroll(dx, dy)
        }
        "key" => link.press_names(&args[1..]),
        "type" => {
            let text = args[1..].join(" ");
            let is_ascii = text.is_ascii() && text.chars().count() <= 120;
            if is_ascii {
                link.type_ascii(&text)
            } else {
                drop(link);
                let mut child = Command::new("wl-copy").arg(&text).spawn().map_err(|e| e.to_string())?;
                let _ = child.wait();
                std::thread::sleep(Duration::from_millis(60));
                let mut l2 = Link::connect()?;
                let v = l2.state.keymap.as_ref().and_then(|m| m.stroke('v', 0, true)).map_or(47, |s| s.key);
                l2.strike(&[LEFT_CTRL, v])
            }
        }
        other => Err(format!("unknown command: {other}")),
    };
    res
}
