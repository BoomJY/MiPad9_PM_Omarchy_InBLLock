#!/usr/bin/env python3
"""MiPad-omarchy-dive daemon: Skydive-style streaming line commands, fast routes, voice pipeline."""
import json
import os
import queue
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dive_core as core
from dive_core import (
    CANCEL_EVENT, TTS_IDLE, RUNTIME_DIR, dive_input, exec_fast_action, fast_route,
    hypr_env, lfm3_online, load_config, log, open_app, open_url, rms_s16,
    run_cmd, speak, transcribe_wav,
)

STATE_PATH = RUNTIME_DIR / "o3-dive-state.json"
TRACE_PATH = RUNTIME_DIR / "o3-dive-trace.json"
SOCK_PATH = RUNTIME_DIR / "o3-dive.sock"
LOCK = threading.RLock()
CHAT_HISTORY = []  # [(user_text, assistant_answer)] last 3 turns
RUN = {"gen": 0, "approval": None, "busy": False}
STATE = {
    "status": "idle",
    "phase": "idle",
    "step": 0,
    "max_steps": 15,
    "title": "XRING Dive",
    "detail": "",
    "transcript": "",
    "answer": "",
    "input_open": False,
    "voice_on": False,
    "level": 0.0,
    "model": "",
    "provider": "",
    "continuous_dialog": True,
    "decision_enabled": False,
    "latency_ms": 0,
    "elapsed_ms": 0,
    "error": "",
    "stream": "",
    "mark": None,
    "ask": None,
    "ask_left": 0,
    "run_id": 0,
    "updated_at": 0,
}

CMD_NAMES = r"URL|APP|CLICK|DOUBLE|MOVE|TYPE!|TYPE|KEY|SCROLL|WAIT|OBSERVE|MARK|SAY|DONE"
CMD_LINE_RE = re.compile(r"^\s*(" + CMD_NAMES + r")\b(?:\s+(.*))?$", re.I)
SEP_PIPE_RE = re.compile(r"\s*(?:\||;)\s*(?=(?:" + CMD_NAMES + r")\b)", re.I)


def _start_run() -> int:
    with LOCK:
        RUN["gen"] += 1
        gen = RUN["gen"]
        RUN["approval"] = None
        RUN["busy"] = False
        CANCEL_EVENT.clear()
        return gen


def _cancel_run():
    with LOCK:
        RUN["gen"] += 1
        RUN["busy"] = False
        ap = RUN["approval"]
        RUN["approval"] = None
        if ap:
            ap["ok"] = False
            ap["ev"].set()
        CANCEL_EVENT.set()


def _invalidate_gen(gen: int) -> bool:
    with LOCK:
        if RUN["gen"] != gen:
            return False
        RUN["gen"] += 1
        RUN["busy"] = False
        CANCEL_EVENT.set()
        return True


def _active(gen: int) -> bool:
    with LOCK:
        return RUN["gen"] == gen and not CANCEL_EVENT.is_set()


def write_state(**updates):
    with LOCK:
        STATE.update(updates)
        STATE["updated_at"] = time.time()
        tmp = STATE_PATH.with_suffix(".tmp")
        try:
            tmp.write_text(json.dumps(STATE, ensure_ascii=False), encoding="utf-8")
            os.replace(tmp, STATE_PATH)
        except Exception as e:
            log(f"state write err: {e}")


def write_trace(trace):
    try:
        TRACE_PATH.write_text(json.dumps(trace, ensure_ascii=False, indent=2), encoding="utf-8")
    except Exception:
        pass


def _remember(text: str, answer: str):
    with LOCK:
        CHAT_HISTORY.append((text, answer))
        if len(CHAT_HISTORY) > 6:
            del CHAT_HISTORY[:-6]


def _screen_is_off() -> bool:
    try:
        st = Path("/tmp/o3_screen_state")
        if st.is_file() and st.read_text(encoding="utf-8", errors="ignore").strip() == "off":
            return True
    except Exception:
        pass
    try:
        rc, out, _ = run_cmd(["hyprctl", "locked"], timeout=1.5)
        if rc == 0 and out.strip().lower() == "true":
            return True
    except Exception:
        pass
    return False


def schedule_continue(cfg: dict):
    """If continuous dialog is enabled, wait for TTS to finish and listen again."""
    if not cfg.get("continuous_dialog", True):
        return

    def _worker():
        deadline = time.time() + 18.0
        while not TTS_IDLE.is_set() and time.time() < deadline:
            if CANCEL_EVENT.is_set():
                return
            time.sleep(0.1)
        for _ in range(8):
            if CANCEL_EVENT.is_set():
                return
            time.sleep(0.1)
        cfg_now = load_config()
        if not cfg_now.get("continuous_dialog", True) or CANCEL_EVENT.is_set():
            return
        if _screen_is_off():
            return
        if STATE.get("status") in ("listening", "transcribing", "thinking", "acting", "asking"):
            return
        log("continuous dialog: re-listening")
        do_voice_capture(continuous=True)

    threading.Thread(target=_worker, daemon=True, name="dive-continue").start()


def finish_with_answer(cfg: dict, text: str, answer: str, title: str = "完成", detail: str = "", elapsed_ms: int = 0, latency_ms: int = 0, step: int = 0, speak_it: bool = True, continue_voice: bool = True):
    with LOCK:
        RUN["busy"] = False
        cur_mark = STATE.get("mark")
        if cur_mark and (time.time() - float(cur_mark.get("ts", 0) or 0) > 3.0):
            cur_mark = None
    _remember(text, answer)
    core._duck_restore()
    write_state(
        status="done", phase="done", step=step, title=title, detail=detail, answer=answer,
        elapsed_ms=elapsed_ms, latency_ms=latency_ms, voice_on=False, level=0.0,
        stream="", mark=cur_mark, ask=None, ask_left=0,
        continuous_dialog=bool(cfg.get("continuous_dialog", True)),
        decision_enabled=bool(cfg.get("decision_enabled", False)),
    )
    if speak_it:
        speak(answer, cfg)
    if continue_voice:
        schedule_continue(cfg)


def _build_line_prompt(cfg: dict) -> str:
    """Minimal single-line command protocol (inspired by Skydive's line actions)."""
    extra = str(cfg.get("instructions", "") or "").strip()
    extra_line = f"\n- {extra}" if extra else ""
    return (
        "You are XRING Dive, a fast visual desktop assistant on Xiaomi Pad 9 Pro Max (1065x710 Hyprland tablet).\n"
        "Reply ONLY minimal single-line commands, separated by newlines (or ' | '). Do NOT use JSON, markdown, or explanations.\n"
        "Commands:\n"
        "URL <https://...>          open in Chromium (use direct URL for sites; bilibili=https://www.bilibili.com; search bilibili=https://search.bilibili.com/all?keyword=<query>)\n"
        "APP <name>                 open app: chromium, alacritty, steam, omacalc, thunar, bilibili\n"
        "CLICK <x> <y> [desc]       click at normalized 0..1000 coords (0,0 top-left, 1000,1000 bottom-right)\n"
        "DOUBLE <x> <y> [desc]      double click\n"
        "MOVE <x> <y>               move pointer\n"
        "TYPE <text>                type text into focused field\n"
        "TYPE! <text>               type text then press Enter\n"
        "KEY <combo>                keys e.g. KEY super+up, KEY ctrl+l, KEY Return, KEY Page_Down\n"
        "SCROLL <dy>                scroll wheel steps (-6..6, positive down); SCROLL <dx> <dy>\n"
        "WAIT <ms>                  wait milliseconds\n"
        "OBSERVE                    capture fresh screen before deciding next step\n"
        "MARK <x> <y> <w> <h> <label>  show a hand-drawn red ring around a target (guide only)\n"
        "SAY <answer>               final answer only, no more actions (concise Simplified Chinese)\n"
        "DONE <summary>             finish after performing actions (concise Simplified Chinese summary)\n"
        "Rules:\n"
        "- The current screen screenshot is attached. Screens after actions arrive automatically; do NOT call OBSERVE unless you need an extra look.\n"
        "- For web requests use URL directly, never open the app launcher to search a website. Avoid guessed URLs that may 404.\n"
        "- Keep each line short. Max 2-3 commands per turn. After actions end with DONE <short Chinese summary>.\n"
        "- Pure questions: reply SAY <short Simplified Chinese answer> and no tool calls.\n"
        "- If the request is unintelligible/noise, reply SAY 没听清，请再说一遍.\n"
        "- Never type into password/card fields; risky send/delete/pay actions will ask the user."
        + extra_line
    )


def _initial_user_text(task: str, meta: dict, hist_block: str) -> str:
    clients = ", ".join(str(c.get("class") or "") for c in (meta.get("clients") or [])[:8])
    cur = meta.get("cursor")
    cur_s = f" | Cursor: {cur[0]},{cur[1]}" if isinstance(cur, list) and len(cur) == 2 else ""
    return (
        f"Task: {task}{hist_block}\n"
        f"Active: {meta.get('app') or ''} | {meta.get('window') or ''}\n"
        f"Open: [{clients}]{cur_s}"
    )


def _after_step_text(step: int, meta: dict, actions_log: list) -> str:
    clients = ", ".join(str(c.get("class") or "") for c in (meta.get("clients") or [])[:8])
    cur = meta.get("cursor")
    cur_s = f" | Cursor: {cur[0]},{cur[1]}" if isinstance(cur, list) and len(cur) == 2 else ""
    actions = "; ".join(actions_log[-6:])
    return (
        f"[Screen after step {step}]\n"
        f"Executed: {actions}\n"
        f"Active: {meta.get('app') or ''} | {meta.get('window') or ''}\n"
        f"Open: [{clients}]{cur_s}"
    )


def _trim_messages(messages: list) -> list:
    if len(messages) <= 7:
        return messages
    # Keep system, initial user (with task), and newest exchange
    return [messages[0], messages[1]] + messages[-4:]


_RISK_RE = re.compile(
    r"(删除|清空|格式化|卸载|付款|支付|购买|下单|转账|发送|发布|提交|密码|注销|关机|重启|"
    r"delete|remove|erase|format|uninstall|pay|purchase|checkout|send|publish|submit|password|rm\s+-rf|sudo)",
    re.I,
)


def _command_risk(fn: str, arg: str) -> str:
    if fn in ("CLICK", "DOUBLE", "KEY", "APP", "TYPE", "TYPE!"):
        m = _RISK_RE.search(arg or "")
        if m:
            # Typing normal prose that merely contains a word is less suspect than pressing a button.
            if fn in ("TYPE", "TYPE!") and m.group(1) in ("发送", "提交", "send", "submit") and len(arg) > 24:
                return ""
            return m.group(1)
    return ""


def _ask_approval(gen: int, fn: str, arg: str, risk_word: str) -> bool:
    title = f"确认执行 {fn}？"
    detail = (arg or risk_word)[:140]
    ev = threading.Event()
    ap = {"ev": ev, "ok": None, "title": title, "detail": detail}
    with LOCK:
        if RUN["gen"] != gen:
            return False
        RUN["approval"] = ap
    wait_s = 60
    deadline = time.time() + wait_s
    write_state(status="asking", phase="asking", title=title, detail=detail,
                ask={"title": title, "detail": detail, "risk": risk_word, "left": wait_s},
                ask_left=wait_s, mark=None)
    while time.time() < deadline:
        if not _active(gen):
            return False
        if ev.wait(0.5):
            ok = bool(ap.get("ok"))
            with LOCK:
                RUN["approval"] = None
            write_state(ask=None, ask_left=0)
            return ok
        left = max(0, int(deadline - time.time()))
        write_state(ask_left=left, ask={"title": title, "detail": detail, "risk": risk_word, "left": left})
    with LOCK:
        RUN["approval"] = None
    write_state(ask=None, ask_left=0)
    return False


def _resolve_approval(ok: bool):
    with LOCK:
        ap = RUN["approval"]
        if ap:
            ap["ok"] = bool(ok)
            ap["ev"].set()
            return True
    return False


def _normalize_url(u: str) -> str:
    u = (u or "").strip().strip("<>\"'")
    if not u:
        return "https://www.google.com"
    if not u.startswith(("http://", "https://", "file://", "chrome://")):
        u = "https://" + u
    return u


def _execute_command(fn: str, arg: str, cfg: dict, gen: int) -> dict:
    """Execute one parsed line command. Returns {'changed':bool, 'title':str, 'desc':str, 'mark':dict|None, 'say':str|None, 'done':str|None}."""
    res = {"changed": False, "title": fn, "desc": arg[:80], "mark": None, "say": None, "done": None}
    arg = (arg or "").strip()
    if fn == "SAY":
        res["say"] = arg.strip().strip('"“”\'')
        res["title"] = res["say"][:36] or "回答"
        return res
    if fn == "DONE":
        res["done"] = arg.strip().strip('"“”\'') or "已完成"
        res["title"] = res["done"][:36]
        return res
    if fn == "URL":
        url = _normalize_url(arg.split()[0] if arg else "https://www.google.com")
        ok = open_url(url)
        res["changed"] = True
        host = re.sub(r"^https?://", "", url).split("/")[0]
        res["title"] = f"打开 {host[:28]}"
        res["desc"] = url
        return res
    if fn == "APP":
        name = arg.split()[0] if arg else ""
        low = name.lower().strip("。.,，")
        if low in ("bilibili", "哔哩哔哩", "b站"):
            open_url("https://www.bilibili.com")
            res["title"] = "打开 Bilibili"
        elif low in ("chromium", "chrome", "浏览器", "browser"):
            open_app("chromium", "")
            res["title"] = "打开 Chromium"
        elif low in ("terminal", "终端", "alacritty"):
            open_app("alacritty", "")
            res["title"] = "打开终端"
        else:
            open_app(name, "")
            res["title"] = f"启动 {name[:24]}"
        res["changed"] = True
        return res
    if fn in ("CLICK", "DOUBLE"):
        parts = arg.split()
        nums = []
        rest_idx = 0
        for i, tok in enumerate(parts[:2]):
            m = re.match(r"-?\d+(?:\.\d+)?", tok)
            if m:
                nums.append(float(m.group(0)))
                rest_idx = i + 1
        if len(nums) < 2:
            res["title"] = f"{fn} 参数无效"
            res["desc"] = arg[:60]
            return res
        x = max(0.0, min(1000.0, nums[0]))
        y = max(0.0, min(1000.0, nums[1]))
        desc = " ".join(parts[rest_idx:]).strip()[:48]
        if fn == "CLICK":
            # optional button word as third token
            btn = "left"
            if parts and rest_idx < len(parts) and parts[rest_idx].lower() in ("left", "right", "middle"):
                btn = parts[rest_idx].lower()
                desc = " ".join(parts[rest_idx + 1:]).strip()[:48]
            dive_input("click", x, y, btn)
            res["changed"] = True
            res["title"] = f"点击 ({int(x)},{int(y)})"
            res["desc"] = desc or "left click"
            res["mark"] = {"kind": "click", "x": x, "y": y, "w": 70, "h": 45, "label": "", "ts": time.time()}
        else:
            dive_input("dblclick", x, y)
            res["changed"] = True
            res["title"] = f"双击 ({int(x)},{int(y)})"
            res["desc"] = desc or "double click"
            res["mark"] = {"kind": "click", "x": x, "y": y, "w": 70, "h": 45, "label": "", "ts": time.time()}
        time.sleep(0.12)
        return res
    if fn == "MOVE":
        parts = arg.split()
        try:
            x = max(0.0, min(1000.0, float(re.match(r"-?\d+(?:\.\d+)?", parts[0]).group(0))))
            y = max(0.0, min(1000.0, float(re.match(r"-?\d+(?:\.\d+)?", parts[1]).group(0))))
        except Exception:
            res["title"] = "MOVE 参数无效"
            return res
        dive_input("move", x, y)
        res["title"] = "移动指针"
        res["mark"] = {"kind": "move", "x": x, "y": y, "w": 0, "h": 0, "label": "", "ts": time.time()}
        return res
    if fn in ("TYPE", "TYPE!"):
        text = re.sub(r'^["“](.*)["”]$', r"\1", arg)
        rc, _, err = dive_input("type", text)
        if fn == "TYPE!":
            time.sleep(0.12)
            dive_input("key", "Return")
        res["changed"] = True
        res["title"] = "输入文本"
        res["desc"] = text[:42] + (" ⏎" if fn == "TYPE!" else "")
        return res
    if fn == "KEY":
        raw = arg.strip()
        keys = [k.strip() for k in re.split(r"[+\s]+", raw) if k.strip()]
        if not keys:
            res["title"] = "KEY 参数无效"
            return res
        rc, _, err = dive_input("key", *keys, timeout=8)
        res["changed"] = True
        res["title"] = f"按键 {'+'.join(keys)}"
        res["desc"] = res["title"]
        return res
    if fn == "SCROLL":
        parts = arg.split()
        nums = []
        for tok in parts[:2]:
            m = re.match(r"-?\d+", tok)
            if m:
                nums.append(int(m.group(0)))
        if len(nums) >= 2:
            dx, dy = nums[0], nums[1]
        elif len(nums) == 1:
            dx, dy = 0, nums[0]
        else:
            dx, dy = 0, 3
        dive_input("scroll", dx, dy)
        res["changed"] = True
        res["title"] = "滚动页面"
        res["desc"] = f"dx={dx} dy={dy}"
        return res
    if fn == "WAIT":
        m = re.search(r"\d+", arg)
        ms = min(4000, max(80, int(m.group(0)))) if m else 800
        time.sleep(ms / 1000.0)
        res["changed"] = False
        res["title"] = f"等待 {ms}ms"
        res["desc"] = f"wait {ms}"
        return res
    if fn == "OBSERVE":
        res["changed"] = True
        res["title"] = "查看屏幕"
        res["desc"] = "observe"
        return res
    if fn == "MARK":
        parts = arg.split(None, 4)
        nums = []
        for tok in parts[:4]:
            m = re.match(r"-?\d+(?:\.\d+)?", tok)
            if m:
                nums.append(float(m.group(0)))
        if len(nums) >= 4:
            label = parts[4] if len(parts) > 4 else ""
            res["mark"] = {"kind": "guide", "x": nums[0], "y": nums[1], "w": nums[2], "h": nums[3], "label": label[:60], "ts": time.time()}
            res["title"] = "标注目标"
            res["desc"] = label[:50]
        return res
    res["title"] = f"忽略 {fn}"
    return res


class _CancelView:
    def __init__(self, gen, step_event):
        self.gen = gen
        self.step_event = step_event

    def is_set(self):
        return CANCEL_EVENT.is_set() or self.step_event.is_set() or not _active(self.gen)


def _translate_tool_calls(obj: dict) -> list:
    """Convert legacy JSON tool_calls into line commands if model ignores line format."""
    segs = []
    for tc in obj.get("tool_calls") or []:
        fn = tc.get("function", {}) if isinstance(tc, dict) else {}
        name = str(fn.get("name") or tc.get("name") or "")
        args = fn.get("arguments") if isinstance(fn, dict) else tc.get("arguments")
        if isinstance(args, str):
            try:
                args = json.loads(args)
            except Exception:
                args = {}
        if not isinstance(args, dict):
            args = {}
        if name == "open_url":
            segs.append(f"URL {args.get('url', '')}")
        elif name == "open_app":
            segs.append(f"APP {args.get('name', '')} {args.get('arg', '')}".strip())
        elif name == "click":
            btn = args.get("button")
            desc = args.get("description") or args.get("desc") or ""
            segs.append(f"CLICK {args.get('x', 500)} {args.get('y', 500)} {btn + ' ' if btn and btn != 'left' else ''}{desc}".strip())
        elif name == "type_text":
            segs.append(("TYPE! " if args.get("submit") else "TYPE ") + str(args.get("text", "")).replace("\n", " "))
        elif name == "press_keys":
            keys = args.get("keys") or []
            segs.append("KEY " + "+".join(str(k) for k in keys))
        elif name == "scroll":
            segs.append(f"SCROLL {args.get('dx', 0)} {args.get('dy', 0)}")
        elif name == "wait":
            segs.append(f"WAIT {args.get('ms', 1000)}")
        elif name == "finish":
            segs.append(f"DONE {args.get('summary', '已完成')}")
        elif name == "annotate":
            segs.append(f"MARK {args.get('x', 500)} {args.get('y', 500)} {args.get('w', 100)} {args.get('h', 50)} {args.get('label', '')}")
    return segs


def _run_line_stream(gen: int, cfg: dict, messages: list, max_tokens: int):
    """Run one model turn with streaming line execution. Returns dict with outcome."""
    cmd_q: "queue.Queue" = queue.Queue()
    step_cancel = threading.Event()
    cancel = _CancelView(gen, step_cancel)
    full = {"text": ""}
    pending = {"buf": ""}
    emitted = {"any": False}

    def emit_segment(seg: str):
        seg = (seg or "").strip()
        if not seg:
            return
        seg = seg.strip("`").strip()
        if seg.startswith(("- ", "* ")):
            seg = seg[2:].strip()
        if not seg:
            return
        m = CMD_LINE_RE.match(seg)
        if m:
            emitted["any"] = True
            cmd_q.put(("cmd", m.group(1).upper(), (m.group(2) or "").strip()))
        else:
            # Not a command: likely prose/JSON; hold for final fallback.
            pending["noncmd"] = (pending.get("noncmd", "") + "\n" + seg).strip()

    def feed(piece: str, full_text: str):
        full["text"] = full_text
        pending["buf"] += piece
        while True:
            buf = pending["buf"]
            if not buf:
                break
            nl = buf.find("\n")
            mp = SEP_PIPE_RE.search(buf)
            cands = []
            if nl >= 0:
                cands.append((nl, nl + 1))
            if mp:
                cands.append((mp.start(), mp.end()))
            if not cands:
                break
            start, end = min(cands, key=lambda x: x[0])
            seg = buf[:start]
            pending["buf"] = buf[end:]
            emit_segment(seg)

    def finalize(text: str):
        if pending["buf"].strip():
            emit_segment(pending["buf"])
            pending["buf"] = ""
        if not emitted["any"]:
            raw = (text or "").strip()
            if not raw:
                return
            # Try JSON fallback (model may ignore line protocol)
            obj = core._extract_json_obj(raw)
            if isinstance(obj, dict):
                if obj.get("tool_calls"):
                    for line in _translate_tool_calls(obj):
                        emit_segment(line)
                    if obj.get("content") and not obj.get("tool_calls"):
                        emit_segment("SAY " + str(obj["content"]))
                    return
                if "answer" in obj:
                    emit_segment("SAY " + str(obj.get("answer") or ""))
                    return
                if "summary" in obj:
                    emit_segment("DONE " + str(obj.get("summary") or ""))
                    return
            # Plain prose fallback
            cleaned = re.sub(r"^```[a-zA-Z]*\s*|\s*```$", "", raw).strip()
            if cleaned:
                emit_segment("SAY " + cleaned.replace("\n", " ")[:300])

    def worker():
        t0 = time.perf_counter()
        try:
            txt, ms = core.stream_chat_lines(
                cfg, messages,
                on_delta=lambda piece, full_text: feed(piece, full_text),
                cancel=cancel,
                max_tokens=max_tokens,
            )
            full["text"] = txt
            finalize(txt)
            cmd_q.put(("__end__", txt, ms))
        except Exception as e:
            cmd_q.put(("__err__", str(e)))

    t_stream = threading.Thread(target=worker, daemon=True, name="dive-stream")
    t_stream.start()
    t_start = time.perf_counter()
    out = {
        "answer": None, "done": None, "raw": "", "err": None, "actions": [],
        "changed": False, "finished": False, "mark": None, "first_cmd_ms": None,
        "step_ms": 0, "llm_ms": 0, "observed_only": False,
    }

    while True:
        if not _active(gen):
            step_cancel.set()
            return out
        try:
            item = cmd_q.get(timeout=0.2)
        except queue.Empty:
            if not t_stream.is_alive() and cmd_q.empty():
                break
            continue
        kind = item[0]
        if kind == "__end__":
            out["raw"] = item[1]
            out["llm_ms"] = item[2]
            break
        if kind == "__err__":
            out["err"] = item[1]
            break
        if kind == "cmd":
            fn, arg = item[1], item[2]
            if not _active(gen):
                step_cancel.set()
                return out
            if out["first_cmd_ms"] is None:
                out["first_cmd_ms"] = int((time.perf_counter() - t_start) * 1000)
            if fn == "SAY":
                ans = arg.strip().strip('"“”\'')
                out["answer"] = ans
                out["raw"] = full["text"]
                write_state(title=ans[:36] or "回答", detail="已生成回答", answer=ans, stream=full["text"][-240:])
                continue
            if fn == "DONE":
                out["done"] = arg.strip().strip('"“”\'') or out["answer"] or "已完成"
                out["finished"] = True
                out["raw"] = full["text"]
                if not out.get("llm_ms"):
                    out["llm_ms"] = max(0, int((time.perf_counter() - t_start) * 1000))
                step_cancel.set()
                break
            # Risky action confirmation
            risk = _command_risk(fn, arg)
            if risk and cfg.get("confirm_risky", True):
                ok = _ask_approval(gen, fn, arg, risk)
                if not _active(gen):
                    return out
                if not ok:
                    out["answer"] = "已取消该操作。"
                    out["finished"] = True
                    out["raw"] = full["text"]
                    step_cancel.set()
                    break
            write_state(status="acting", phase="acting", title="执行中…", detail=f"流式执行 · {fn}")
            res = _execute_command(fn, arg, cfg, gen)
            if not _active(gen):
                return out
            if res.get("mark"):
                out["mark"] = res["mark"]
            if fn == "OBSERVE":
                out["observed_only"] = True
            if res.get("changed"):
                out["changed"] = True
            if fn != "OBSERVE":
                desc = (res.get("desc") or "").strip()
                title = (res.get("title") or fn).strip()
                out["actions"].append(f"{title}" + (f" ({desc[:32]})" if desc and desc not in title else ""))
            write_state(
                status="acting", phase="acting",
                title=(res.get("title") or fn)[:36],
                detail=(res.get("desc") or "")[:90] or f"第 {len(out['actions'])} 项动作",
                mark=res.get("mark") or STATE.get("mark"),
                stream=full["text"][-240:],
                latency_ms=out["first_cmd_ms"] or 0,
            )
            # Fast pace: small 80ms animation beat between actions
            time.sleep(float(cfg.get("action_gap_ms", 80)) / 1000.0)
    step_cancel.set()
    out["raw"] = out["raw"] or full["text"]
    out["step_ms"] = int((time.perf_counter() - t_start) * 1000)
    return out


def _fast_reply(reply: str, action: str) -> str:
    if action.startswith("url:"):
        return reply.replace("正在打开", "已打开").replace("正在搜索：", "已搜索：").replace("正在搜索", "已搜索：")
    if action.startswith("app:"):
        return reply.replace("正在打开", "已启动").replace("正在", "")
    return reply


def _small_cmd_to_action(cmd_line: str) -> tuple[str, str]:
    """Convert a local router CMD output into (reply, fast_action) or ('', '')."""
    raw = (cmd_line or "").strip()
    if not raw:
        return "", ""
    # Accept multiple `|`-separated commands; keep first executable fast action.
    first = raw.split("|")[0].strip()
    parts = first.split(" ", 1)
    op = parts[0].strip().upper()
    arg = parts[1].strip() if len(parts) > 1 else ""
    if op == "URL":
        u = core._normalize_url(arg.split()[0] if arg else "")
        return f"正在打开 {arg[:32]}", f"url:{u}"
    if op == "APP":
        name = arg.split()[0].lower() if arg else ""
        aliases = {
            "bilibili": ("正在打开 Bilibili", "url:https://www.bilibili.com"),
            "b站": ("正在打开 Bilibili", "url:https://www.bilibili.com"),
            "chromium": ("正在打开 Chromium 浏览器", "app:chromium"),
            "chrome": ("正在打开 Chromium 浏览器", "app:chromium"),
            "calculator": ("正在打开计算器", "app:omacalc"),
            "计算器": ("正在打开计算器", "app:omacalc"),
            "filemanager": ("正在打开文件管理器", "app:thunar"),
            "thunar": ("正在打开文件管理器", "app:thunar"),
            "terminal": ("正在打开终端", "app:alacritty"),
            "alacritty": ("正在打开终端", "app:alacritty"),
            "steam": ("正在打开 Steam", "app:steam-panvk"),
            "python": ("正在打开 Python", "app:alacritty"),
        }
        if name in aliases:
            return aliases[name]
        if name:
            return f"正在启动 {name[:24]}", f"app:{name}"
    if op == "WIN" and arg:
        w = arg.split()[0].lower()
        # Only non-destructive window ops are allowed on the 0.8B fast path;
        # close is handled by fast_route or the main brain to avoid mis-close.
        if w in ("minimize", "maximize", "fullscreen"):
            return f"正在执行窗口操作：{w}", f"win:{w}"
        return "", ""
    if op == "MEDIA" and arg:
        m = arg.split()[0].lower()
        if m in ("play", "pause", "next", "prev"):
            return f"正在执行媒体操作：{m}", f"media:{m}"
        return "", ""
    if op == "VOL" and arg:
        v = arg.split()[0].lower()
        v = {"+": "up", "-": "down"}.get(v, v)
        if v in ("mute", "up", "down"):
            return f"正在调整音量：{v}", f"audio:{v}"
        return "", ""
    return "", ""


_SCREEN_ACTION_RE = re.compile(
    r"(点击|双击|长按|输入|回车|滚动|滑动|拖|移动|划|标注|标出|红圈|找.*(?:按钮|图标|文字|输入框|搜索框)|定位|搜索框|输入框|按钮|图标|滚动条)"
)
_SCREEN_QUESTION_RE = re.compile(
    r"(屏幕上|屏幕里|屏幕上面|当前屏幕|当前页面|这个页面|这一页|这个界面|当前界面|现在.*(显示|页面|画面|播放)|"
    r"画面里|画面中|界面里|界面中|这里.*(是什么|有什么|显示|写着)|能看到什么|看到什么|显示了什么|显示的是什么|"
    r"主要内容|主要显示|是什么内容|什么内容|在讲什么|讲的什么|标题是什么|写的什么|写的是什么|是什么|有什么)"
)


def _try_small_router(text: str, cfg: dict) -> tuple[str, str, str] | None:
    """Local 0.8B intent routing with lightweight guards. Returns (intent, reply, action) or None."""
    if not bool(cfg.get("small_router_enabled", True)):
        return None
    # Guard 1: screen-interaction commands should never be turned into a fast app/url launch.
    if _SCREEN_ACTION_RE.search(text):
        return "screen", "", ""
    # Guard 2: pure screen-reading questions go straight to the 450M VLM fast answer.
    if _SCREEN_QUESTION_RE.search(text) and not re.search(r"(点击|双击|输入|回车|滚动|滑动|标注|标出|红圈|打开|启动|关闭|关掉|搜索|音量|播放|暂停|下一首|静音|切到|切换)", text):
        if re.search(r"(屏幕|页面|界面|画面|图里|图中|窗口|桌面|当前|这里|现在)", text):
            return "screen", "", ""
    if not core.small_router_online():
        if not core.ensure_small_models("router"):
            log("small router unavailable; skipping")
            return None
    intent, payload = core.small_router_decide(text, timeout=float(cfg.get("small_router_timeout", 2.0)))
    if intent == "say":
        ans = payload[4:].strip() if payload.upper().startswith("SAY ") else payload
        if ans:
            return "say", ans, "say:"
    if intent == "cmd":
        reply, action = _small_cmd_to_action(payload)
        if action:
            return "cmd", reply, action
        return None
    if intent in ("chat", "screen"):
        return intent, "", ""
    return None


def _small_vision_hint(cfg: dict, task: str) -> str:
    """Cheap local 450M VLM gloss to prime small_main; returns '' when unavailable."""
    if not bool(cfg.get("small_vision_enabled", True)):
        return ""
    if not core.small_vision_online():
        if not core.ensure_small_models("vision"):
            return ""
    img = core.capture_screen_small(scale=0.48, quality=70)
    if not img:
        return ""
    prompt = task[:80] if task else "用简体中文一句话说出屏幕上主要界面。"
    txt, ms = core.small_vision_caption(
        img,
        prompt=f"这是当前电脑屏幕截图。用户任务：{prompt}\n请用简体中文一句话说出主要界面、当前页面/应用、可见的关键文字或按钮。不超过60字。",
        max_tokens=56,
        timeout=6.0,
    )
    if txt:
        log(f"small vision ({ms}ms): {txt[:90]}")
        return txt
    return ""


def _is_chat_only_no_screen(text: str) -> bool:
    """Pure text Q&A / translation / joke / coding that never needs screen or actions."""
    t = (text or "").strip()
    if not t:
        return False
    # Never let a small local model hallucinate realtime facts or operate UI/desktop.
    if re.search(r"(天气|气温|下雨|几点|几号|日期|星期几|周几|今天.*(时间|日期)|点击|双击|长按|输入|回车|滚动|滑动|拖|移动|划|标注|标出|红圈|找|定位|打开|启动|进入|关闭|关掉|最小化|最大化|全屏|切到|切换|搜索|搜一下|拍照|截屏|截图|音量|播放|暂停|下一首|上一首|静音|屏幕|页面|窗口|界面|桌面|图标|按钮|搜索框|地址栏|标签页|菜单|图片|视频里)", t):
        return False
    if re.match(r"^(?:请)?(?:帮我)?(?:翻译|译成|翻成|用英文|用中文|写个|写一个|写段|写一段|编写|生成|解释|说明)", t):
        return True
    if re.search(r"(讲个笑话|说个笑话|来点笑话|讲笑话|笑话一个|你是谁|你叫什么|你好|您好|谢谢|早上好|晚上好|在吗|随便聊聊|陪我聊|算一下|等于几|等于多少)", t):
        return True
    if re.match(r"^(?:什么是|为什么|怎么|如何|解释一下|介绍一下)", t) and len(t) <= 40:
        return True
    if re.search(r"(写.*(?:代码|函数|脚本|程序|排序))", t) and len(t) <= 40:
        return True
    # Short pure Q&A without action verbs.
    if len(t) <= 36 and re.search(r"(是什么|是多少|等于|区别|定义|意思|怎么看|为什么|吗[？?]?$|[？?]$)", t):
        return True
    return False


def _try_small_chat(text: str, cfg: dict) -> tuple[str, str, int]:
    """Local MiniCPM5-1B fast Chinese Q&A for pure text questions. Returns (reply, source, ms)."""
    if not bool(cfg.get("small_cpm_enabled", True)):
        return "", "", 0
    if not core.small_cpm_online():
        if not core.ensure_small_models("cpm"):
            return "", "", 0
    reply, ms = core.small_cpm_reply(text, timeout=float(cfg.get("small_cpm_timeout", 6.0)))
    if not reply:
        return "", "", 0
    bad = ("无法提供", "无法进行", "对不起，我无法", "抱歉，我")
    if any(b in reply[:24] for b in bad):
        return "", "", 0
    return reply, "minicpm5-1b", ms


def run_task(text: str, gen: int = None, from_voice: bool = False):
    if gen is None:
        gen = _start_run()
    with LOCK:
        RUN["busy"] = True
    cfg = load_config()
    t_start = time.perf_counter()
    log(f"task: {text!r} (gen={gen})")
    write_state(
        status="thinking", phase="thinking", title="思考中…", detail=text[:80], transcript=text,
        answer="", error="", stream="", mark=None, ask=None, ask_left=0,
        continuous_dialog=bool(cfg.get("continuous_dialog", True)),
        decision_enabled=bool(cfg.get("decision_enabled", False)),
    )

    fast = fast_route(text)
    if fast:
        reply, action = fast
        ans = _fast_reply(reply, action)
        write_state(status="acting", phase="acting", title=reply[:36], detail="极速路径 0ms", transcript=text, answer="", error="", elapsed_ms=0, latency_ms=0, step=0)
        exec_fast_action(action)
        ms = int((time.perf_counter() - t_start) * 1000)
        finish_with_answer(cfg, text, ans, title=reply[:36], detail=f"极速路径 · {ms}ms", elapsed_ms=ms, latency_ms=ms, continue_voice=from_voice)
        return

    # --- Local <=1B small-model layer ---
    # 1) Qwen3.5-0.8B fast router decides: direct fast cmd / chat / needs screen.
    small_intent = None
    small_reply = ""
    small_action = ""
    if bool(cfg.get("small_router_enabled", True)):
        sr = _try_small_router(text, cfg)
        if sr is not None:
            small_intent, small_reply, small_action = sr
            log(f"small router: {small_intent} reply={small_reply[:40]!r} action={small_action[:60]!r}")
    if small_intent == "say":
        ms = int((time.perf_counter() - t_start) * 1000)
        finish_with_answer(cfg, text, small_reply, title=small_reply[:36], detail=f"本地0.8B · {ms}ms",
                           elapsed_ms=ms, latency_ms=ms, continue_voice=from_voice)
        return
    if small_intent == "cmd" and small_action:
        reply = small_reply or "正在执行"
        write_state(status="acting", phase="acting", title=reply[:36], detail="本地0.8B 快路由", transcript=text,
                    answer="", error="", elapsed_ms=0, latency_ms=0, step=0)
        exec_fast_action(small_action)
        ans = _fast_reply(reply, small_action)
        ms = int((time.perf_counter() - t_start) * 1000)
        finish_with_answer(cfg, text, ans, title=reply[:36], detail=f"本地0.8B快路由 · {ms}ms",
                           elapsed_ms=ms, latency_ms=ms, continue_voice=from_voice)
        return
    # 1b) Local MiniCPM5-1B fast Chinese chat for pure text questions (no screen needed).
    if small_intent in ("chat", None) and _is_chat_only_no_screen(text) and bool(cfg.get("small_cpm_enabled", True)) and bool(cfg.get("small_cpm_fast_answer", True)):
        try:
            cpm_txt, cpm_src, cpm_ms = _try_small_chat(text, cfg)
            if cpm_txt:
                write_state(answer=cpm_txt, title=cpm_txt[:36], detail=f"本地MiniCPM5-1B · {cpm_ms}ms", latency_ms=cpm_ms,
                            stream=cpm_txt)
                ms = int((time.perf_counter() - t_start) * 1000)
                log(f"small cpm fast answer: {cpm_txt[:80]!r} ({cpm_ms}ms)")
                finish_with_answer(cfg, text, cpm_txt, title=cpm_txt[:36], detail=f"本地1B快答 · {ms}ms",
                                   elapsed_ms=ms, latency_ms=cpm_ms, continue_voice=from_voice)
                return
        except Exception as e:
            log(f"small cpm fast path err: {e}")
    # 2) Local LFM2.5-VL-450M fast screen answer ONLY for pure screen-reading questions.
    _pure_screen_q = bool(_SCREEN_QUESTION_RE.search(text))
    _not_action = not bool(_SCREEN_ACTION_RE.search(text)) and not bool(re.search(
        r"(打开|启动|关闭|关掉|最小化|最大化|全屏|搜索|音量|播放|暂停|下一首|上一首|静音|切到|切换)", text))
    _screen_subject = bool(re.search(r"(屏幕|页面|界面|画面|图里|图中|窗口|桌面|当前|这里|现在)", text))
    if small_intent == "screen" and _pure_screen_q and _not_action and _screen_subject and bool(cfg.get("small_vision_enabled", True)) and bool(cfg.get("small_vision_fast_answer", True)):
        try:
            if not core.small_vision_online():
                core.ensure_small_models("vision")
            sv_img = core.capture_screen_small(scale=0.50, quality=74)
            sv_txt, sv_ms = core.small_vision_caption(
                sv_img,
                prompt=f"这是当前电脑屏幕截图。用简体中文直接回答：{text}\n不超过45字，只输出答案。",
                max_tokens=48,
                timeout=5.5,
            )
            if sv_txt and not any(b in sv_txt for b in ("无法", "看不清", "抱歉")):
                write_state(answer=sv_txt, title=sv_txt[:36], detail=f"本地450M · {sv_ms}ms", latency_ms=sv_ms,
                            stream=sv_txt)
                ms = int((time.perf_counter() - t_start) * 1000)
                log(f"small vision fast answer: {sv_txt[:80]!r} ({sv_ms}ms)")
                finish_with_answer(cfg, text, sv_txt, title=sv_txt[:36], detail=f"本地450M · {ms}ms",
                                   elapsed_ms=ms, latency_ms=sv_ms, continue_voice=from_voice)
                return
        except Exception as e:
            log(f"small vision fast path err: {e}")

    prov = cfg.get("provider", "minimax")
    if prov != "opencode" and not core.get_api_key(cfg):
        with LOCK:
            RUN["busy"] = False
        write_state(status="error", phase="error", title="缺少 API Key", detail="请在 config.toml 配置 api_key", error="no api key", voice_on=False)
        return

    model = cfg.get("model", "opencode-go/deepseek-v4.1-flash")
    # For screen tasks, prefer the ultra-fast cloud model for first pass if enabled.
    if small_intent == "screen" and bool(cfg.get("small_main_use_flash_fast", True)) and "deepseek-v4.1-flash" in model and not model.endswith("-fast"):
        model = "opencode-go/deepseek-v4.1-flash-fast"
    max_steps = int(cfg.get("max_steps", 15))
    write_state(status="thinking", phase="thinking", step=0, max_steps=max_steps, model=model, provider=prov,
                title="分析任务…", detail=text[:80], transcript=text, answer="", error="", stream="", mark=None)

    b64, meta = core.capture_screen(cfg)
    # Local 450M VLM hint for screen/chat tasks (sub-second/1s, small prompt boost).
    vision_hint = ""
    if bool(cfg.get("small_vision_enabled", True)) and small_intent != "cmd":
        try:
            vision_hint = _small_vision_hint(cfg, text)
        except Exception as e:
            log(f"vision hint err: {e}")
    sys_prompt = _build_line_prompt(cfg)
    if small_intent:
        sys_prompt += f"\n- Local 0.8B router hint: {small_intent}. Follow it unless screenshot clearly contradicts."
    if vision_hint:
        sys_prompt += f"\n- Local 450M vision gloss: {vision_hint[:200]}"
    hist_lines = []
    with LOCK:
        for u_prev, a_prev in CHAT_HISTORY[-3:]:
            hist_lines.append(f"User: {u_prev}\nAssistant: {a_prev[:160]}")
    hist_block = ("\n[Previous conversation]\n" + "\n".join(hist_lines)) if hist_lines else ""
    user_content = [{"type": "text", "text": _initial_user_text(text, meta, hist_block)}]
    if b64:
        user_content.append({"type": "image_url", "image_url": {"url": f"data:image/jpeg;base64,{b64}"}})
    messages = [{"role": "system", "content": sys_prompt}, {"role": "user", "content": user_content}]
    trace = {"task": text, "model": model, "provider": prov, "protocol": "lines-stream",
             "router": small_intent or "bypass", "vision_hint": vision_hint[:160], "steps": [], "total_ms": 0}
    last_capture_ms = meta.get("capture_ms", 0)
    max_tokens = int(cfg.get("stream_max_tokens", 220))

    for step in range(1, max_steps + 1):
        if not _active(gen):
            with LOCK:
                RUN["busy"] = False
            return
        step_entry = {"step": step, "capture_ms": last_capture_ms}
        last_capture_ms = 0
        write_state(status="thinking", phase="thinking", step=step, max_steps=max_steps,
                    title="思考中…", detail=(f"第 {step} 步 · {text[:48]}"), stream="", mark=None)
        t_turn = time.perf_counter()
        step_cfg = dict(cfg)
        step_cfg["model"] = model
        res = _run_line_stream(gen, step_cfg, messages, max_tokens)
        if not _active(gen):
            with LOCK:
                RUN["busy"] = False
            return
        step_entry["llm_ms"] = res["llm_ms"]
        step_entry["first_cmd_ms"] = res["first_cmd_ms"]
        step_entry["commands"] = res["actions"]
        step_entry["action_ms"] = max(0, int((time.perf_counter() - t_turn) * 1000) - int(res["llm_ms"] or 0))
        if res["err"]:
            log(f"llm error step {step}: {res['err']}")
            trace["steps"].append(step_entry)
            trace["total_ms"] = int((time.perf_counter() - t_start) * 1000)
            write_trace(trace)
            with LOCK:
                RUN["busy"] = False
            core._duck_restore()
            write_state(status="error", phase="error", voice_on=False, title="模型调用失败", detail=str(res["err"])[:120], error=str(res["err"])[:200])
            return

        trace["steps"].append(step_entry)
        write_trace(trace)
        elapsed = int((time.perf_counter() - t_start) * 1000)

        if res["finished"]:
            ans = res["done"] or res["answer"] or "已完成"
            if res["answer"] and not res["actions"]:
                ans = res["answer"]
            trace["total_ms"] = elapsed
            write_trace(trace)
            finish_with_answer(cfg, text, ans, title=(res["answer"] or ans)[:36], detail=f"{elapsed}ms · {step} 步 · 流式",
                               elapsed_ms=elapsed, latency_ms=int(res["llm_ms"] or 0), step=step, continue_voice=from_voice)
            return

        # No DONE: if there was a SAY and no actions, finish now with the answer.
        if res["answer"] and not res["changed"] and not res["observed_only"]:
            trace["total_ms"] = elapsed
            write_trace(trace)
            finish_with_answer(cfg, text, res["answer"], title=res["answer"][:36], detail=f"{elapsed}ms · {step} 步",
                               elapsed_ms=elapsed, latency_ms=int(res["llm_ms"] or 0), step=step, continue_voice=from_voice)
            return

        # No commands at all: finish with raw/answer or error
        if not res["actions"] and not res["changed"] and not res["observed_only"]:
            ans = res["answer"] or ""
            if not ans and res["raw"]:
                obj = core._extract_json_obj(res["raw"])
                if isinstance(obj, dict) and "answer" in obj:
                    ans = str(obj.get("answer") or "")
                else:
                    ans = res["raw"].strip().replace("\n", " ")[:300]
            if not ans:
                ans = "已完成。"
            trace["total_ms"] = elapsed
            write_trace(trace)
            finish_with_answer(cfg, text, ans, title=ans[:36], detail=f"{elapsed}ms · {step} 步",
                               elapsed_ms=elapsed, latency_ms=int(res["llm_ms"] or 0), step=step, continue_voice=from_voice)
            return

        # Feed result back and take a new screenshot for the next step.
        messages.append({"role": "assistant", "content": res["raw"] or "\n".join(res["actions"])})
        if res["changed"] or res["observed_only"]:
            time.sleep(float(cfg.get("settle_ms", 160)) / 1000.0)
            b64, meta = core.capture_screen(cfg)
            last_capture_ms = meta.get("capture_ms", 0)
            next_text = _after_step_text(step, meta, res["actions"])
            next_content = [{"type": "text", "text": next_text}]
            if b64:
                next_content.append({"type": "image_url", "image_url": {"url": f"data:image/jpeg;base64,{b64}"}})
            messages.append({"role": "user", "content": next_content})
        else:
            messages.append({"role": "user", "content": f"Continue from step {step}. No screen change."})
        messages = _trim_messages(messages)

    elapsed = int((time.perf_counter() - t_start) * 1000)
    trace["total_ms"] = elapsed
    write_trace(trace)
    with LOCK:
        RUN["busy"] = False
    core._duck_restore()
    write_state(status="done", phase="done", voice_on=False, title="达到步骤上限", detail="请把任务说得更具体",
                answer="步数已达上限，已停在当前页面。", elapsed_ms=elapsed, stream="", mark=None, ask=None)


# ------------------------- Voice pipeline -------------------------

_COMMIT_WORDS = ("确认", "确定", "可以", "好的", "同意", "执行", "confirm", "yes", "ok")
_DENY_WORDS = ("取消", "不要", "不行", "算了", "拒绝", "no", "cancel")
_STOP_WORDS = ("停止", "停下", "暂停", "别动了", "stop", "halt")
_CLOSE_WORDS = ("关闭", "退出", "退出语音", "关闭语音", "退出dive", "关闭dive", "close")


def _spoken_control(text: str, cfg: dict) -> bool:
    """Handle spoken confirmation / stop / close. Returns True when consumed."""
    t = re.sub(r"[。！？!?.,，\s]+", "", (text or "").lower())
    if not t:
        return True
    # Approval pending
    with LOCK:
        asking = STATE.get("status") == "asking" or RUN.get("approval") is not None
    if asking:
        if any(w in t for w in _COMMIT_WORDS):
            log(f"voice approve: {text!r}")
            _resolve_approval(True)
            return True
        if any(w in t for w in _DENY_WORDS):
            log(f"voice deny: {text!r}")
            _resolve_approval(False)
            return True
    if any(w in t for w in _STOP_WORDS) and len(t) <= 8:
        log(f"voice stop: {text!r}")
        _cancel_run()
        write_state(status="idle", phase="idle", voice_on=False, level=0.0, title="已停止", detail="", answer="", stream="", mark=None, ask=None)
        core._duck_restore()
        return True
    if any(w in t for w in _CLOSE_WORDS) and len(t) <= 10:
        log(f"voice close: {text!r}")
        _cancel_run()
        write_state(status="idle", phase="idle", voice_on=False, level=0.0, title="XRING Dive", detail="", transcript="", answer="", stream="", mark=None, ask=None)
        core._duck_restore()
        return True
    return False


def do_voice_capture(continuous: bool = False):
    gen = _start_run()
    cfg = load_config()
    if not core.asr_available(cfg):
        write_state(status="error", phase="error", title="语音识别离线", detail="请启动 8080 本地模型或检查 Whisper", error="asr offline", voice_on=False)
        return
    # Wait for in-flight TTS to finish before opening the mic.
    if not continuous:
        deadline = time.time() + 8.0
        while not TTS_IDLE.is_set() and time.time() < deadline and _active(gen):
            time.sleep(0.05)
    detail = "连续对话 · 点击停止结束" if continuous else "说完自动发送 · 点击停止"
    write_state(status="listening", phase="listening", voice_on=True, title="正在聆听…", detail=detail, transcript="", answer="", error="", level=0.0, stream="", mark=None, ask=None)
    ducked = False
    try:
        if bool(cfg.get("lower_sound", True)):
            ducked = core._duck_lower()
    except Exception:
        ducked = False
    try:
        proc = subprocess.Popen(
            ["parec", "--raw", "--format=s16le", "--channels=1", "--rate=16000", "--latency-msec=40", "--client-name=XRING Dive"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=hypr_env(), stdin=subprocess.DEVNULL,
        )
    except Exception as e:
        if ducked:
            core._duck_restore()
        write_state(status="error", phase="error", voice_on=False, title="无法打开麦克风", detail=str(e)[:120], error=str(e)[:160])
        return
    chunk_bytes = 1280  # 40ms @ 16kHz mono s16le
    pre_roll = bytearray()
    audio = bytearray()
    noise_floor = 75.0
    speech_started = False
    active_chunks = 0
    quiet_chunks = 0
    peak_rms = 0.0
    max_audio = 16000 * 2 * 14
    min_active = 2 if not continuous else 2
    floor_min = 170.0 if not continuous else 190.0
    t_patience = time.perf_counter()
    try:
        while _active(gen):
            data = proc.stdout.read(chunk_bytes)
            if not data or len(data) < chunk_bytes:
                break
            rms = rms_s16(data)
            if rms > peak_rms:
                peak_rms = rms
            level = min(1.0, (rms / 3600.0) ** 0.5)
            threshold = max(floor_min, min(1500.0, noise_floor * 2.35))
            if not speech_started:
                pre_roll.extend(data)
                if len(pre_roll) > 6400:
                    del pre_roll[: len(pre_roll) - 6400]
                if rms >= threshold:
                    active_chunks += 1
                    if active_chunks >= min_active:
                        speech_started = True
                        quiet_chunks = 0
                        audio.extend(pre_roll)
                        pre_roll.clear()
                        write_state(level=level, detail="检测到语音，正在录音…")
                else:
                    active_chunks = 0
                    if rms < 700.0:
                        noise_floor = max(55.0, min(600.0, noise_floor * 0.90 + rms * 0.10))
                    if time.perf_counter() - t_patience > 12.0:
                        if ducked:
                            core._duck_restore()
                            ducked = False
                        write_state(status="idle", phase="idle", voice_on=False, title="未检测到语音", detail="点击语音或按 SUPER+D 重试", level=0.0)
                        return
                    if int((time.perf_counter() - t_patience) * 1000) % 300 < 45:
                        write_state(level=level)
            else:
                audio.extend(data)
                if int(time.perf_counter() * 1000) % 140 < 45:
                    write_state(level=level)
                if rms >= threshold * 0.78:
                    quiet_chunks = 0
                else:
                    quiet_chunks += 1
                # 14 quiet 40ms chunks = 560ms trailing silence -> faster than old 760ms
                if quiet_chunks >= 14 or len(audio) >= max_audio:
                    break
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=1.0)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass
        if ducked and _active(gen):
            core._duck_restore()
            ducked = False

    if (not _active(gen)) or len(audio) < 4800 or peak_rms < floor_min * 0.85:
        if ducked:
            core._duck_restore()
        if _active(gen):
            write_state(status="idle", phase="idle", voice_on=False, level=0.0, title="", detail="")
        return
    write_state(status="transcribing", phase="transcribing", level=0.0, title="正在识别…", detail="XRING 语音引擎")
    t0 = time.perf_counter()
    try:
        text = transcribe_wav(bytes(audio), cfg)
    except Exception as e:
        log(f"transcribe err: {e}")
        write_state(status="error", phase="error", voice_on=False, title="语音识别失败", detail=str(e)[:120], error=str(e)[:160])
        return
    if not _active(gen):
        return
    ms = int((time.perf_counter() - t0) * 1000)
    log(f"transcribed ({ms}ms): {text!r}")
    if not text:
        write_state(status="idle", phase="idle", voice_on=False, title="没听清", detail="靠近麦克风再说一遍，或点击输入文字", transcript="")
        return
    if _spoken_control(text, cfg):
        return
    write_state(transcript=text, title=text[:32], detail=f"识别完成 {ms}ms", latency_ms=ms)
    run_task(text, gen=gen, from_voice=True)


def handle_client(conn: socket.socket):
    try:
        conn.settimeout(2.0)
        raw = conn.recv(65536).decode("utf-8", "ignore").strip()
        if not raw:
            return
        parts = raw.split(" ", 1)
        cmd = parts[0]
        arg = parts[1] if len(parts) > 1 else ""
        if cmd == "ask":
            _cancel_run()
            gen = _start_run()
            threading.Thread(target=run_task, args=(arg, gen), daemon=True).start()
            conn.sendall(b'{"ok":true}\n')
        elif cmd == "voice":
            _cancel_run()
            threading.Thread(target=do_voice_capture, args=(False,), daemon=True).start()
            conn.sendall(b'{"ok":true}\n')
        elif cmd == "approve":
            ok = _resolve_approval(True)
            conn.sendall(json.dumps({"ok": ok}).encode("utf-8") + b"\n")
        elif cmd == "deny":
            ok = _resolve_approval(False)
            conn.sendall(json.dumps({"ok": ok}).encode("utf-8") + b"\n")
        elif cmd == "providers":
            cfg = load_config()
            conn.sendall((json.dumps(core.list_providers_info(cfg), ensure_ascii=False) + "\n").encode("utf-8"))
        elif cmd == "save-config":
            try:
                upd = json.loads(arg) if arg.strip() else {}
                allowed = {
                    "provider", "model", "api_base", "voice_reply", "tts_volume",
                    "continuous_dialog", "decision_enabled", "decision_base",
                    "decision_model", "thinking",
                    "small_router_enabled", "small_vision_enabled", "small_cpm_enabled",
                    "small_main_use_flash_fast", "small_vision_fast_answer", "small_cpm_fast_answer",
                    "max_steps",
                }
                clean = {k: v for k, v in upd.items() if k in allowed}
                if "tts_volume" in clean:
                    try:
                        clean["tts_volume"] = round(max(0.0, min(1.0, float(clean["tts_volume"]))), 2)
                    except Exception:
                        clean.pop("tts_volume", None)
                if "max_steps" in clean:
                    try:
                        clean["max_steps"] = max(1, min(30, int(clean["max_steps"])))
                    except Exception:
                        clean.pop("max_steps", None)
                if clean.get("provider") == "local":
                    clean.setdefault("thinking", False)
                core.save_config(clean)
                cfg2 = load_config()
                write_state(
                    model=str(cfg2.get("model", "")),
                    provider=str(cfg2.get("provider", "")),
                    voice_reply=bool(cfg2.get("voice_reply", True)),
                    continuous_dialog=bool(cfg2.get("continuous_dialog", True)),
                    decision_enabled=bool(cfg2.get("decision_enabled", False)),
                    detail="配置已更新",
                )
                conn.sendall(b'{"ok":true}\n')
            except Exception as e:
                conn.sendall(json.dumps({"ok": False, "error": str(e)}).encode("utf-8") + b"\n")
        elif cmd == "test-tts":
            cfg = load_config()
            if arg.strip():
                try:
                    cfg["tts_volume"] = max(0.0, min(1.0, float(arg.strip())))
                except Exception:
                    pass
            speak(f"你好，我是 XRING Dive，语音播报已就绪，音量 {int(round(float(cfg.get('tts_volume', 0.8)) * 100))}%。", cfg, sync=True, force=True)
            conn.sendall(b'{"ok":true}\n')
        elif cmd == "replay-tts":
            with LOCK:
                last = STATE.get("answer") or ""
            speak(last, load_config(), force=True)
            conn.sendall(b'{"ok":true}\n')
        elif cmd == "clear":
            _cancel_run()
            core._duck_restore()
            write_state(status="idle", phase="idle", voice_on=False, level=0.0, title="XRING Dive", detail="就绪",
                        transcript="", answer="", error="", step=0, elapsed_ms=0, latency_ms=0,
                        stream="", mark=None, ask=None, ask_left=0)
            conn.sendall(b'{"ok":true}\n')
        elif cmd == "stop":
            _cancel_run()
            core._duck_restore()
            write_state(status="idle", phase="idle", voice_on=False, level=0.0, title="已停止", detail="", stream="", mark=None, ask=None)
            conn.sendall(b'{"ok":true}\n')
        elif cmd == "state":
            with LOCK:
                conn.sendall((json.dumps(STATE, ensure_ascii=False) + "\n").encode("utf-8"))
        elif cmd == "ping":
            conn.sendall(b'{"ok":true,"service":"mipad-dive"}\n')
        else:
            conn.sendall(json.dumps({"ok": False, "error": f"unknown cmd {cmd}"}).encode("utf-8") + b"\n")
    except Exception as e:
        log(f"sock err: {e}")
    finally:
        try:
            conn.close()
        except Exception:
            pass


def _prewarm():
    try:
        cfg = load_config()
        if core.sensevoice_available():
            core._start_sv_worker(cfg)
            log("sensevoice worker prewarmed")
        elif core.whisper_available():
            core._start_whisper_worker(cfg)
            log("whisper worker prewarmed")
        if bool(cfg.get("small_router_enabled", True)) or bool(cfg.get("small_vision_enabled", True)) or bool(cfg.get("small_cpm_enabled", True)):
            ok = core.ensure_small_models("all")
            log(f"small models prewarm: ok={ok} router={core.small_router_online()} vision={core.small_vision_online()} cpm={core.small_cpm_online()}")
    except Exception as e:
        log(f"prewarm skipped: {e}")


def main():
    if SOCK_PATH.exists():
        try:
            SOCK_PATH.unlink()
        except Exception:
            pass
    core._duck_restore()
    try:
        (RUNTIME_DIR / "o3-dive-hide-shot").write_text("0", encoding="utf-8")
    except Exception:
        pass
    cfg = load_config()
    write_state(
        status="idle", phase="idle", title="XRING Dive", detail="就绪",
        model=str(cfg.get("model", "")),
        provider=str(cfg.get("provider", "")),
        max_steps=int(cfg.get("max_steps", 15)),
        continuous_dialog=bool(cfg.get("continuous_dialog", True)),
        decision_enabled=bool(cfg.get("decision_enabled", False)),
        voice_reply=bool(cfg.get("voice_reply", True)),
        stream="", mark=None, ask=None, ask_left=0,
    )
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(SOCK_PATH))
    srv.listen(8)
    os.chmod(SOCK_PATH, 0o600)
    log(f"daemon listening on {SOCK_PATH} (asr_sv={core.sensevoice_available()} whisper={core.whisper_available()} small_router={core.small_router_online()} small_vision={core.small_vision_online()} small_cpm={core.small_cpm_online()} line-stream)")
    threading.Thread(target=_prewarm, daemon=True, name="dive-prewarm").start()

    def _sig(_s, _f):
        _cancel_run()
        core._duck_restore()
        try:
            core._stop_sv_worker()
        except Exception:
            pass
        try:
            core._stop_whisper_worker()
        except Exception:
            pass
        try:
            srv.close()
        except Exception:
            pass
        sys.exit(0)

    signal.signal(signal.SIGTERM, _sig)
    signal.signal(signal.SIGINT, _sig)
    while True:
        try:
            conn, _ = srv.accept()
            threading.Thread(target=handle_client, args=(conn,), daemon=True).start()
        except OSError:
            break


if __name__ == "__main__":
    main()
