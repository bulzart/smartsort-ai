import json
import os
import re
import threading
import time
import traceback
from datetime import datetime
from pathlib import Path
from typing import Literal

import uvicorn
from fastapi import FastAPI, Request
from fastapi.concurrency import run_in_threadpool
from fastapi.responses import HTMLResponse, PlainTextResponse
from fastapi.staticfiles import StaticFiles
from google import genai
from google.genai import types
from pydantic import BaseModel, Field

# ===================== CONFIG =====================================
PRIMARY_MODEL = "gemini-3.5-flash-lite"
FALLBACK_MODEL = "gemini-3.8-flash"
CONFIDENCE_THRESHOLD = 0.70

BASE_DIR = Path(__file__).resolve().parent
SAVE_DIR = BASE_DIR / "gemini_autosave"
DASHBOARD_FILE = BASE_DIR / "dashboard.html"
SAVE_DIR.mkdir(exist_ok=True)

# Written next to the photos:
#   captures.js   one line per saved snapshot. It is a script, not plain JSON, so that
#                 dashboard.html can also read it when opened as a file, without the bridge.
#   session.json  the current counts and history, so a bridge restart does not lose them.
CAPTURES_FILE = SAVE_DIR / "captures.js"
SESSION_FILE = SAVE_DIR / "session.json"
CAPTURES_PREFIX = "window.SMARTSORT_CAPTURES = "
PHOTO_NAME = re.compile(r"^(recyclable|non_recyclable|not_sure|empty)_(\d{13})\.jpg$")

if not os.environ.get("GEMINI_API_KEY"):
    raise RuntimeError("GEMINI_API_KEY environment variable is not set.")

client = genai.Client()
app = FastAPI(title="SmartSort AI Bridge")
app.mount("/images", StaticFiles(directory=str(SAVE_DIR)), name="images")

# ===================== HELPERS ====================================
def log(msg: str) -> None:
    ts = datetime.now().strftime("%H:%M:%S.%f")[:-3]
    print(f"[{ts}] {msg}", flush=True)


def safe_header(value: object, max_len: int = 120) -> str:
    text = str(value).replace("\r", " ").replace("\n", " ").strip()
    return text.encode("ascii", "ignore").decode("ascii")[:max_len]


# ===================== SCHEMA & PROMPT ============================
class SortDecision(BaseModel):
    label: Literal["recyclable", "non_recyclable", "empty"]
    confidence: float = Field(ge=0.0, le=1.0)
    item: str = Field(description="Short 2-6 word description of the object on the tray")


PROMPT = """You are the vision classifier inside SmartSort, an enclosed smart waste-sorting bin.
The camera looks straight down at a flat beige cardboard seesaw tray.

Classify ONLY the waste object placed ON TOP of the tray into EXACTLY one label:
- "recyclable": clean aluminum/metal cans, PET plastic bottles (intact or crushed), clean paper or cardboard boxes/tubes placed on top of the tray.
- "non_recyclable": foil-lined snack wrappers, multi-layer pouches, styrofoam/polystyrene, thin plastic film/bags, disposable white plastic cups, medicine blister packs, dirty/food-soiled or mixed waste.
- "empty": bare beige cardboard tray with no separate object placed on it.

Do NOT classify the beige cardboard tray surface itself as recyclable cardboard.
Ignore tape marks, pivot rod edges, and dark chamber walls."""

# ===================== IN-MEMORY TELEMETRY ========================
state = {
    "next_id": 1,
    "model": PRIMARY_MODEL,
    "stats": {
        "total": 0,
        "recyclable": 0,
        "non_recyclable": 0,
        "not_sure": 0,
        "empty": 0,
        "avg_latency_ms": 0,
    },
    "latencies_ms": [],
    "latest": None,
    "history": [],
}
state_lock = threading.Lock()
captures: list[dict] = []
last_stamp = 0  # photo names use the time in ms, never the same one twice


# ===================== SAVED SNAPSHOTS ============================
def write_text_safely(path: Path, text: str) -> None:
    """Replace a file in one step. A failure is logged and never stops a sort cycle."""
    tmp = path.with_name(path.name + ".tmp")
    try:
        tmp.write_text(text, encoding="utf-8")
        for attempt in range(5):
            try:
                os.replace(tmp, path)
                return
            except PermissionError:  # Windows: the dashboard is reading it right now
                if attempt == 4:
                    raise
                time.sleep(0.05)
    except OSError as ex:
        log(f"[WARN] Could not write {path.name}: {ex}")


def save_captures() -> None:
    lines = ",\n".join(json.dumps(c) for c in captures)
    write_text_safely(CAPTURES_FILE, f"{CAPTURES_PREFIX}[\n{lines}\n];\n")


def save_session() -> None:
    write_text_safely(SESSION_FILE, json.dumps(state))


def load_captures() -> None:
    known = {}
    if CAPTURES_FILE.exists():
        try:
            text = CAPTURES_FILE.read_text(encoding="utf-8").strip()
            for c in json.loads(text.removeprefix(CAPTURES_PREFIX).removesuffix(";")):
                known[c["file"]] = c
        except Exception as ex:
            backup = SAVE_DIR / f"captures_damaged_{int(time.time() * 1000)}.js"
            CAPTURES_FILE.replace(backup)
            log(f"[WARN] captures.js was unreadable, kept as {backup.name}: {ex}")

    # The photos on disk decide what is listed. Older ones, saved before this list
    # existed, only have the verdict and time from their file name.
    for photo in SAVE_DIR.glob("*.jpg"):
        match = PHOTO_NAME.match(photo.name)
        if photo.name in known:
            captures.append(known[photo.name])
        elif match:
            taken = datetime.fromtimestamp(int(match.group(2)) / 1000)
            captures.append({
                "file": photo.name,
                "timestamp": taken.isoformat(timespec="seconds"),
                "verdict": match.group(1),
                "confidence": None,
                "item": "",
                "latency_ms": None,
                "model": "",
            })
    captures.sort(key=lambda c: (c["timestamp"], c["file"]))
    save_captures()
    log(f"[LOAD] {len(captures)} saved snapshots in {SAVE_DIR}")


def load_session() -> None:
    if not SESSION_FILE.exists():
        return
    try:
        saved = json.loads(SESSION_FILE.read_text(encoding="utf-8"))
        if saved.keys() != state.keys() or saved["stats"].keys() != state["stats"].keys():
            raise ValueError("unexpected content")
        state.update(saved)
        log(f"[LOAD] Continuing the last session ({state['stats']['total']} scans)")
    except Exception as ex:
        log(f"[WARN] Starting a new session, session.json was unreadable: {ex}")


load_captures()
load_session()


def classify_jpeg(jpeg_bytes: bytes) -> tuple[str, SortDecision, str, int, str]:
    last_err = None
    for idx, model_id in enumerate((PRIMARY_MODEL, FALLBACK_MODEL), start=1):
        try:
            log(f"[GEMINI #{idx}] Calling {model_id} with {len(jpeg_bytes)} bytes...")
            t0 = time.perf_counter()
            response = client.models.generate_content(
                model=model_id,
                contents=[
                    types.Part.from_bytes(data=jpeg_bytes, mime_type="image/jpeg"),
                    PROMPT,
                ],
                config=types.GenerateContentConfig(
                    response_mime_type="application/json",
                    response_schema=SortDecision,
                ),
            )
            latency_ms = int((time.perf_counter() - t0) * 1000)

            candidates = getattr(response, "candidates", None) or []
            finish_reason = (
                str(getattr(candidates[0], "finish_reason", "UNKNOWN"))
                if candidates
                else "NO_CANDIDATES"
            )
            usage = getattr(response, "usage_metadata", None)
            in_tok = getattr(usage, "prompt_token_count", "?") if usage else "?"
            out_tok = getattr(usage, "candidates_token_count", "?") if usage else "?"
            raw_text = response.text

            log(
                f"[GEMINI #{idx}] {model_id} replied in {latency_ms}ms | "
                f"finish={finish_reason} | tokens in={in_tok} out={out_tok}"
            )
            log(f"[GEMINI #{idx}] Raw JSON: {raw_text}")

            if not raw_text:
                raise ValueError(f"Empty response text (finish_reason={finish_reason})")

            decision = SortDecision.model_validate_json(raw_text)

            if decision.label == "empty" and decision.confidence >= CONFIDENCE_THRESHOLD:
                verdict = "empty"
                reason = "empty_tray"
            elif decision.confidence < CONFIDENCE_THRESHOLD:
                verdict = "not_sure"
                reason = f"low_confidence({decision.confidence:.2f}<{CONFIDENCE_THRESHOLD:.2f})"
            else:
                verdict = decision.label
                reason = "classified"

            log(
                f"[DECISION] verdict={verdict} | raw={decision.label} "
                f"({decision.confidence:.2f}) | item='{decision.item}' | reason={reason}"
            )
            return verdict, decision, model_id, latency_ms, reason
        except Exception as ex:
            last_err = ex
            log(f"[WARN] {model_id} FAILED: {type(ex).__name__}: {ex}")
            traceback.print_exc()

    raise last_err


# ===================== ROUTES =====================================
@app.get("/", response_class=HTMLResponse)
def serve_dashboard():
    if DASHBOARD_FILE.exists():
        return DASHBOARD_FILE.read_text(encoding="utf-8")
    return """<!doctype html><html><body style='font-family:sans-serif;padding:2rem'>
    <h2>SmartSort AI Bridge is running</h2>
    <p>Drop <code>dashboard.html</code> into the same folder as <code>smartsort_gemini_bridge.py</code> and refresh.</p>
    <p>Health check: <a href="/ping">/ping</a> | Live state JSON: <a href="/api/state">/api/state</a></p>
    </body></html>"""


@app.get("/ping", response_class=PlainTextResponse)
def ping(request: Request):
    client_ip = request.client.host if request.client else "unknown"
    log(f"[PING] from {client_ip}")
    return "pong"


@app.get("/api/state")
def get_state():
    with state_lock:
        return {
            "online": True,
            "model": state["model"],
            "stats": dict(state["stats"]),
            "latest": state["latest"],
            "history": list(state["history"]),
        }


@app.post("/api/reset")
def reset_state():
    with state_lock:
        state["next_id"] = 1
        state["stats"] = {
            "total": 0,
            "recyclable": 0,
            "non_recyclable": 0,
            "not_sure": 0,
            "empty": 0,
            "avg_latency_ms": 0,
        }
        state["latencies_ms"].clear()
        state["latest"] = None
        state["history"].clear()
        save_session()
    log("[STATE] Reset counters and history (saved photos are kept)")
    return {"reset": True}


@app.post("/classify", response_class=PlainTextResponse)
async def classify(request: Request):
    client_ip = request.client.host if request.client else "unknown"
    jpeg_bytes = await request.body()
    log(f"[REQ] POST /classify from {client_ip} | {len(jpeg_bytes)} bytes")

    if len(jpeg_bytes) < 500 or not jpeg_bytes.startswith(b"\xff\xd8"):
        head_hex = jpeg_bytes[:8].hex() if jpeg_bytes else "empty"
        log(f"[REJECT] Invalid JPEG (len={len(jpeg_bytes)}, head={head_hex})")
        return PlainTextResponse(
            content="Invalid or empty JPEG payload",
            status_code=400,
            headers={"X-Reason": f"invalid_jpeg_len_{len(jpeg_bytes)}"},
        )

    # Save the snapshot before asking Gemini, so it is kept whatever happens next.
    global last_stamp
    stamp = last_stamp = max(int(time.time() * 1000), last_stamp + 1)
    photo = SAVE_DIR / f"pending_{stamp}.jpg"
    try:
        photo.write_bytes(jpeg_bytes)
    except OSError as ex:
        log(f"[WARN] Could not save the photo: {ex}")
        photo = None

    try:
        # In a worker thread: the dashboard keeps getting answers while Gemini thinks.
        verdict, decision, used_model, latency_ms, reason = await run_in_threadpool(
            classify_jpeg, jpeg_bytes
        )
    except Exception as ex:
        reason = f"api_error:{type(ex).__name__}"
        log(f"[ERR] All models failed -> returning not_sure ({reason}: {ex})")
        verdict = "not_sure"
        decision = SortDecision(
            label="non_recyclable",
            confidence=0.0,
            item=f"API error: {type(ex).__name__}",
        )
        used_model = "error"
        latency_ms = 0

    if photo:
        try:
            photo = photo.rename(SAVE_DIR / f"{verdict}_{stamp}.jpg")
        except OSError as ex:
            log(f"[WARN] Photo keeps its temporary name: {ex}")
        log(f"[SAVE] {photo}")

    result = {
        "timestamp": datetime.now().isoformat(timespec="seconds"),
        "verdict": verdict,
        "confidence": round(decision.confidence, 3),
        "item": decision.item,
        "latency_ms": latency_ms,
    }
    with state_lock:
        entry = {
            "id": state["next_id"],
            **result,
            "image_url": f"/images/{photo.name}" if photo else "",
        }
        state["next_id"] += 1
        state["model"] = used_model
        state["latest"] = entry
        state["history"].insert(0, entry)
        state["history"] = state["history"][:50]

        state["stats"]["total"] += 1
        state["stats"][verdict] += 1
        if latency_ms > 0:
            state["latencies_ms"].append(latency_ms)
            state["stats"]["avg_latency_ms"] = int(
                sum(state["latencies_ms"]) / len(state["latencies_ms"])
            )
        save_session()
        if photo:
            captures.append({"file": photo.name, **result, "model": used_model})
            save_captures()

    headers = {
        "X-Model": safe_header(used_model),
        "X-Raw-Label": safe_header(decision.label),
        "X-Confidence": f"{decision.confidence:.2f}",
        "X-Item": safe_header(decision.item),
        "X-Latency-Ms": str(latency_ms),
        "X-Reason": safe_header(reason),
    }
    log(f"[RESP] Sending '{verdict}' back to {client_ip}\n" + "-" * 55)
    return PlainTextResponse(content=verdict, status_code=200, headers=headers)


if __name__ == "__main__":
    log(f"=== SmartSort Gemini Bridge (primary={PRIMARY_MODEL}, fallback={FALLBACK_MODEL}) ===")
    log("Listening on http://0.0.0.0:5000")
    uvicorn.run(app, host="0.0.0.0", port=5000)