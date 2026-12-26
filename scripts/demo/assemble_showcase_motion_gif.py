#!/usr/bin/env python3
"""Assemble captured 960x540 motion frames into a loop-friendly engineering or plain GIF.

Uses Pillow only (bundled Windows Python in this workspace):
  python scripts/demo/assemble_showcase_motion_gif.py \
    --frames artifacts/ecommerce-showcase/motion_<timestamp>/frames \
    --out demo-site/ecommerce-motion.gif \
    --poster demo-site/ecommerce-motion-poster.png \
    --manifest-out artifacts/ecommerce-showcase/motion_<timestamp>/gif_manifest.json

Profiles:
* engineering (default for an 18,000 ms capture): 18 s, 216 frames, 12 fps,
  demo-site/ecommerce-motion.gif / ecommerce-motion-poster.png, poster frame 204.
* plain (25,000 ms lay-audience cut): 25 s, 300 frames, 12 fps,
  demo-site/ecommerce-motion-plain.gif / ecommerce-motion-plain-poster.png,
  poster frame 282. "auto" picks the profile from the capture manifest.

Design notes:
* A single global palette is built from deterministic thumbnails of every captured
  frame (MEDIANCUT, dither=NONE). Every frame is mapped to that shared palette so
  colors cannot flicker due to per-frame palette drift.
* GIF delays are stored in 1/100 s units. 12 fps has no exact centisecond delay, so
  this script uses nearest-centisecond cumulative rounding: the delays are 80 ms or
  90 ms and sum to exactly the profile duration (18,000 ms or 25,000 ms).
* If the GIF exceeds --max-bytes, palette size is reduced and the GIF is re-encoded
  without changing resolution, frame count, or timing. The smallest-limit logic never
  silently changes the 960x540 / 12 fps / profile-duration spec.
* Optional --keyframes-dir and --contact-sheet export review images from the final
  decoded GIF so palette/compression problems are visible in QA.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import shutil
import sys
import time
from datetime import datetime
from pathlib import Path

try:
    from PIL import Image, ImageDraw, ImageFont
except Exception as exc:  # pragma: no cover - environment guard
    sys.stderr.write(
        "Error: Pillow is required. Use the bundled Windows Python, e.g.\n"
        "  C:\\Users\\Administrator\\.dsh\\dsh-runtimes\\dsh-primary-runtime\\dependencies\\python\\python.exe\n"
        f"Original import error: {exc}\n"
    )
    raise SystemExit(2)

EXPECTED_RUN_ID = "all_20261226_130028"
PROFILES = {
    "engineering": {
        "spec": {
            "width": 960,
            "height": 540,
            "fps": 12,
            "durationMs": 18000,
            "frames": 216,
            "loop": 0,
        },
        "poster_frame": 204,
        "poster_time_label": "17.0 s",
        "title": "18 秒看懂 BusTub + Raft 电商订单事件 · GIF 关键帧抽检",
        "keyframes": [
            (0.5, "订单账本 · 开场"),
            (2.5, "订单账本 · 定格"),
            (4.8, "并发复制"),
            (7.4, "SIGKILL + 切主"),
            (8.2, "同请求重试"),
            (10.4, "故障恢复 · 最终态"),
            (12.5, "对账与回退"),
            (14.3, "PITR 边界"),
            (15.2, "对账与 PITR · 收束"),
            (17.5, "六幕结果 · 定格"),
        ],
        "default_out": "demo-site/ecommerce-motion.gif",
        "default_poster": "demo-site/ecommerce-motion-poster.png",
        "limitations": [
            "Mechanism animation driven by real-run JSON, not a live recording.",
            "Silent by design; no audio track.",
            "GIF delays are quantized to centiseconds (80/90 ms alternating pattern; total exact 18,000 ms).",
            "PITR is demonstrated for the 160-event prefix only; full 220-event restore fails on this build near the ~186-row ceiling and is shown as a hard limit.",
            "Data provenance is the single primary run all_20261226_130028; no numbers from other runs are mixed in.",
        ],
    },
    "plain": {
        "spec": {
            "width": 960,
            "height": 540,
            "fps": 12,
            "durationMs": 25000,
            "frames": 300,
            "loop": 0,
        },
        "poster_frame": 282,
        "poster_time_label": "23.5 s",
        "title": "25 秒看懂版 · BusTub + Raft 订单账本可靠性 · GIF 关键帧抽检",
        "keyframes": [
            (0.5, "这是什么 · 开场"),
            (2.8, "这是什么 · 账本定格"),
            (5.0, "正常写入 · 多数派确认"),
            (8.0, "正常写入 · 三档全部成功"),
            (11.0, "主节点宕机 · 切主"),
            (12.2, "同一笔订单重发 · 不重复记账"),
            (14.2, "主节点宕机 · 结果定格"),
            (16.8, "写错数据 · 回到第 160 笔"),
            (19.3, "写错数据 · 边界说明"),
            (23.5, "结果 · 完整总结定格"),
        ],
        "default_out": "demo-site/ecommerce-motion-plain.gif",
        "default_poster": "demo-site/ecommerce-motion-plain-poster.png",
        "limitations": [
            "Lay-audience explanation cut driven by the committed real-run JSON; it is a mechanism animation, not a live recording.",
            "Silent by design; no audio track.",
            "GIF delays are quantized to centiseconds (200 x 80 ms + 100 x 90 ms; total exact 25,000 ms; effective 12 fps).",
            "PITR is demonstrated for the 160-event prefix only; full 220-event restore fails on this build near the ~186-row ceiling and is shown as a hard limit.",
            "Data provenance is the single primary run all_20261226_130028; no numbers from other runs are mixed in.",
            "The lay-audience comprehension blind test is documented but has not yet been conducted on human viewers.",
        ],
    },
}
ACTIVE_PROFILE_NAME = "engineering"
ACTIVE_PROFILE = PROFILES[ACTIVE_PROFILE_NAME]
SPEC = dict(ACTIVE_PROFILE["spec"])
KEYFRAME_TIMES = list(ACTIVE_PROFILE["keyframes"])


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def log(message: str) -> None:
    print(message, flush=True)


def positive_int(value: str) -> int:
    try:
        number = int(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"expected an integer, got {value!r}") from exc
    if number <= 0:
        raise argparse.ArgumentTypeError(f"expected a positive integer, got {number}")
    return number


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Assemble captured motion frames into a consistent-palette 960x540, 12 fps engineering (18 s) or plain (25 s) GIF.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Example:\n"
            "  python scripts/demo/assemble_showcase_motion_gif.py \\\n"
            "    --frames artifacts/ecommerce-showcase/motion_<ts>/frames \\\n"
            "    --out demo-site/ecommerce-motion.gif \\\n"
            "    --poster demo-site/ecommerce-motion-poster.png \\\n"
            "    --manifest-out artifacts/ecommerce-showcase/motion_<ts>/gif_manifest.json \\\n"
            "    --keyframes-dir artifacts/ecommerce-showcase/motion_<ts>/keyframes \\\n"
            "    --contact-sheet artifacts/ecommerce-showcase/motion_<ts>/contact_sheet.png\n"
            "\n"
            "The plain 25 s cut auto-selects from its capture manifest; pass --profile plain\n"
            "to be explicit (defaults then point at ecommerce-motion-plain.* and frame 282).\n"
        ),
    )
    parser.add_argument("--frames", required=True, help="Directory containing frame_0000.png ... frame_<N-1>.png")
    parser.add_argument("--profile", choices=("auto", "engineering", "plain"), default="auto", help="Motion profile; auto reads the capture manifest duration and falls back to engineering (default: auto)")
    parser.add_argument("--out", default=None, help="Final GIF path (default: profile-specific demo-site/ecommerce-motion[-plain].gif)")
    parser.add_argument("--poster", default=None, help="Poster PNG path (default: profile-specific demo-site/ecommerce-motion[-plain]-poster.png)")
    parser.add_argument("--manifest-out", default=None, help="GIF manifest JSON path (default: <frames>/../gif_manifest.json)")
    parser.add_argument("--capture-manifest", default=None, help="Capture manifest path (default: <frames>/../capture_manifest.json)")
    parser.add_argument("--poster-frame", type=int, default=None, help="Captured frame index used as the poster (default: engineering 204 = 17.0 s; plain 282 = 23.5 s)")
    parser.add_argument("--colors", type=positive_int, default=256, help="Maximum global palette colors, 16..256 (default: 256)")
    parser.add_argument("--max-bytes", type=positive_int, default=8_000_000, help="Target maximum GIF size in bytes (default: 8,000,000)")
    parser.add_argument("--hard-max-bytes", type=positive_int, default=10_000_000, help="Hard maximum GIF size in bytes (default: 10,000,000)")
    parser.add_argument("--keyframes-dir", default=None, help="Optional directory to export keyframes decoded from the final GIF")
    parser.add_argument("--contact-sheet", default=None, help="Optional PNG path for a contact sheet decoded from the final GIF")
    parser.add_argument("--allow-missing-capture-manifest", action="store_true", help="Proceed without capture_manifest.json (frame count/shape checks still apply)")
    parser.add_argument("--no-auto-palette-reduction", action="store_true", help="Do not reduce palette colors if the GIF is larger than --max-bytes")
    return parser.parse_args(argv)


def resolve_profile(args: argparse.Namespace, frames_dir: Path) -> tuple[str, dict]:
    """Select the fixed spec/profile without guessing beyond the capture manifest."""
    requested = args.profile
    if requested == "auto":
        candidate = Path(args.capture_manifest) if args.capture_manifest else frames_dir.parent / "capture_manifest.json"
        chosen = "engineering"
        if candidate.is_file():
            try:
                raw = json.loads(candidate.read_text(encoding="utf-8"))
                duration = (raw.get("spec") or {}).get("durationMs")
            except Exception as exc:
                raise RuntimeError(f"Could not read capture manifest while selecting profile: {candidate}: {exc}") from exc
            if duration == PROFILES["plain"]["spec"]["durationMs"]:
                chosen = "plain"
            elif duration != PROFILES["engineering"]["spec"]["durationMs"]:
                raise RuntimeError(
                    f"Unsupported capture durationMs={duration!r} in {candidate}; "
                    "expected 18000 (engineering) or 25000 (plain). Pass --profile explicitly if the manifest is absent."
                )
    else:
        chosen = requested
    return chosen, PROFILES[chosen]


def centisecond_delays(frames: int, total_ms: int) -> list[int]:
    """Nearest-centisecond cumulative rounding; exact total duration in 10 ms units."""
    total_cs = int(round(total_ms / 10))
    delays: list[int] = []
    prev = 0
    for i in range(1, frames + 1):
        cur = int(round(i * total_cs / frames))
        delays.append(cur - prev)
        prev = cur
    return delays


def load_capture_manifest(args: argparse.Namespace, frames_dir: Path, frame_paths: list[Path]) -> tuple[dict | None, Path | None]:
    manifest_path = Path(args.capture_manifest) if args.capture_manifest else frames_dir.parent / "capture_manifest.json"
    if not manifest_path.exists():
        if args.allow_missing_capture_manifest:
            log(f"[assemble] WARN capture manifest missing (allowed): {manifest_path}")
            return None, None
        raise RuntimeError(
            f"Capture manifest not found: {manifest_path}. Run capture_showcase_motion.mjs first, "
            "or pass --capture-manifest / --allow-missing-capture-manifest."
        )
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest.get("failed"):
        raise RuntimeError(f"Capture manifest marks a failed capture: {manifest_path}")
    spec = manifest.get("spec") or {}
    if manifest.get("complete") is not True:
        raise RuntimeError(
            f"Capture is incomplete ({manifest.get('complete')!r}); run a full {SPEC['frames']}-frame capture before assembling."
        )
    for key, expected in (
        ("width", SPEC["width"]),
        ("height", SPEC["height"]),
        ("fps", SPEC["fps"]),
        ("durationMs", SPEC["durationMs"]),
        ("totalFrames", SPEC["frames"]),
        ("capturedFrames", SPEC["frames"]),
    ):
        if spec.get(key) != expected:
            raise RuntimeError(f"Capture manifest spec.{key}={spec.get(key)!r}, expected {expected!r}")
    if spec.get("startFrame") != 0 or spec.get("endFrame") != SPEC["frames"] - 1:
        raise RuntimeError(f"Capture manifest frame range is not 0..{SPEC['frames'] - 1}: {spec.get('startFrame')}..{spec.get('endFrame')}")
    run_id = manifest.get("dataRunId")
    if run_id != EXPECTED_RUN_ID:
        raise RuntimeError(f"Capture was driven by another data run ({run_id!r}); expected {EXPECTED_RUN_ID!r}")
    meta = manifest.get("motionMeta") or {}
    if meta:
        for key in ("width", "height", "fps", "durationMs", "frames"):
            if meta.get(key) != SPEC[key]:
                raise RuntimeError(f"Capture motionMeta.{key}={meta.get(key)!r}, expected {SPEC[key]!r}")
    facts = manifest.get("factChecks") or []
    if not facts or not all(isinstance(f, dict) and f.get("ok") is True for f in facts):
        raise RuntimeError("Capture manifest factChecks are missing or contain failures")
    if manifest.get("consoleErrors"):
        raise RuntimeError(f"Capture manifest reports console errors: {manifest['consoleErrors']!r}")
    recorded = manifest.get("frames") or []
    if len(recorded) != SPEC["frames"]:
        raise RuntimeError(f"Capture manifest lists {len(recorded)} frames; expected {SPEC['frames']}")
    for i, (entry, path) in enumerate(zip(recorded, frame_paths)):
        if entry.get("index") != i:
            raise RuntimeError(f"Capture manifest frame order mismatch at {i}: {entry.get('index')!r}")
        if entry.get("width") != SPEC["width"] or entry.get("height") != SPEC["height"]:
            raise RuntimeError(f"Capture manifest records wrong dimensions for frame {i}")
        actual_hash = sha256_file(path)
        if actual_hash != entry.get("sha256"):
            raise RuntimeError(f"SHA256 mismatch for {path.name}: file {actual_hash} != manifest {entry.get('sha256')}")
        if path.stat().st_size != entry.get("bytes"):
            raise RuntimeError(f"Byte-size mismatch for {path.name}")
    log(f"[assemble] capture manifest verified: {manifest_path} ({len(facts)} fact checks, {SPEC['frames']} frame hashes match)")
    return manifest, manifest_path


def discover_frames(frames_dir: Path) -> list[Path]:
    if not frames_dir.is_dir():
        raise RuntimeError(f"Frames directory not found: {frames_dir}")
    expected = [frames_dir / f"frame_{i:04d}.png" for i in range(SPEC["frames"])]
    missing = [p.name for p in expected if not p.is_file()]
    if missing:
        preview = ", ".join(missing[:8])
        raise RuntimeError(f"Frames directory is missing {len(missing)} expected PNG(s): {preview}{'...' if len(missing) > 8 else ''}")
    extras = sorted(p.name for p in frames_dir.glob("frame_*.png") if p.name not in {e.name for e in expected})
    if extras:
        raise RuntimeError(f"Unexpected extra frame files in {frames_dir}: {', '.join(extras[:8])}")
    return expected


def build_palette_sheet(frame_paths: list[Path], thumb_w: int = 240, thumb_h: int = 135, cols: int = 12) -> Image.Image:
    rows = math.ceil(len(frame_paths) / cols)
    sheet = Image.new("RGB", (cols * thumb_w, rows * thumb_h), (7, 11, 18))
    for i, path in enumerate(frame_paths):
        with Image.open(path) as img:
            if img.size != (SPEC["width"], SPEC["height"]):
                raise RuntimeError(f"{path.name} is {img.size}, expected {(SPEC['width'], SPEC['height'])}")
            thumb = img.convert("RGB").resize((thumb_w, thumb_h), Image.Resampling.NEAREST)
            sheet.paste(thumb, ((i % cols) * thumb_w, (i // cols) * thumb_h))
    return sheet


def quantize_frame_rgb(path: Path) -> Image.Image:
    with Image.open(path) as img:
        rgb = img.convert("RGB")
        return rgb.copy()


def encode_gif(
    frame_paths: list[Path],
    palette_sheet: Image.Image,
    colors: int,
    delays_ms: list[int],
    temp_path: Path,
) -> tuple[int, Image.Image]:
    """Quantize all frames to one shared palette and write a full-canvas GIF."""
    palette_img = palette_sheet.quantize(
        colors=colors, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE
    )
    p_frames: list[Image.Image] = []
    for i, path in enumerate(frame_paths):
        with Image.open(path) as img:
            if img.size != (SPEC["width"], SPEC["height"]):
                raise RuntimeError(f"{path.name} is {img.size}, expected {(SPEC['width'], SPEC['height'])}")
            p_frames.append(
                img.convert("RGB").quantize(palette=palette_img, dither=Image.Dither.NONE)
            )
    # Temp filename ends with .gif so Pillow's save_all path is used predictably.
    p_frames[0].save(
        temp_path,
        format="GIF",
        save_all=True,
        append_images=p_frames[1:],
        duration=delays_ms,
        loop=SPEC["loop"],
        optimize=True,
        disposal=1,
    )
    size = temp_path.stat().st_size
    # Return palette image for manifest details; callers drop p_frames after return.
    return size, palette_img


def palette_unique_colors(palette_img: Image.Image) -> int:
    raw = palette_img.getpalette() or []
    triples = {tuple(raw[i : i + 3]) for i in range(0, len(raw) - 2, 3)}
    return len(triples)


def scan_gif_palette_structure(gif_path: Path) -> dict:
    """Parse GIF blocks to verify that every frame uses identical palette RGB tables.

    Pillow's optimized delta frames are decoded as composited RGB and re-emit the
    same palette as a local color table. Reading the binary structure separates
    that decoder detail from actual palette consistency.
    """
    data = gif_path.read_bytes()
    if len(data) < 13 or data[:6] not in (b"GIF87a", b"GIF89a"):
        raise RuntimeError("Not a GIF file")

    def read_u16(offset: int) -> int:
        return int.from_bytes(data[offset : offset + 2], "little")

    def skip_sub_blocks(pos: int) -> int:
        while True:
            n = data[pos]
            pos += 1
            if n == 0:
                return pos
            pos += n

    width, height = read_u16(6), read_u16(8)
    packed = data[10]
    pos = 13
    global_palette = b""
    gct_entries = 0
    if packed & 0x80:
        gct_entries = 1 << ((packed & 0x07) + 1)
        global_palette = data[pos : pos + 3 * gct_entries]
        pos += 3 * gct_entries

    color_tables: list[bytes] = []
    if global_palette:
        color_tables.append(global_palette)
    frames = 0
    frames_with_local_table = 0
    gce_count = 0
    loop = None
    extensions: set[str] = set()
    lzw_sizes: set[int] = set()
    subrectangles = 0
    trailer = False

    while pos < len(data):
        marker = data[pos]
        pos += 1
        if marker == 0x3B:  # trailer
            trailer = True
            break
        if marker == 0x21:  # extension
            label = data[pos]
            pos += 1
            if label == 0xF9:  # graphic control extension
                block_size = data[pos]
                pos += 1
                gce_count += 1
                if data[pos + block_size] != 0:
                    raise RuntimeError("Malformed GIF graphic-control extension")
                pos += block_size + 1
            elif label == 0xFF:  # application extension
                block_size = data[pos]
                pos += 1
                app_id = data[pos : pos + block_size]
                pos += block_size
                blocks = []
                while True:
                    n = data[pos]
                    pos += 1
                    if n == 0:
                        break
                    blocks.append(data[pos : pos + n])
                    pos += n
                if app_id[:11] in (b"NETSCAPE2.0", b"ANIMEXTS1.0") and blocks and len(blocks[0]) >= 3:
                    loop = int.from_bytes(blocks[0][1:3], "little")
                extensions.add(app_id.decode("latin1", errors="replace"))
            else:
                pos = skip_sub_blocks(pos)
        elif marker == 0x2C:  # image descriptor
            desc = data[pos : pos + 9]
            if len(desc) != 9:
                raise RuntimeError("Truncated GIF image descriptor")
            pos += 9
            left, top = read_u16(pos - 9), read_u16(pos - 7)
            fw, fh = int.from_bytes(desc[4:6], "little"), int.from_bytes(desc[6:8], "little")
            image_packed = desc[8]
            frames += 1
            if image_packed & 0x80:
                local_entries = 1 << ((image_packed & 0x07) + 1)
                local_palette = data[pos : pos + 3 * local_entries]
                pos += 3 * local_entries
                frames_with_local_table += 1
                color_tables.append(local_palette)
            lzw_sizes.add(data[pos])
            pos += 1
            pos = skip_sub_blocks(pos)
            if (left, top, fw, fh) != (0, 0, width, height):
                subrectangles += 1
        else:
            raise RuntimeError(f"Unknown GIF block marker 0x{marker:02x} at byte {pos - 1}")

    if not trailer:
        raise RuntimeError("GIF trailer 0x3B not found")
    distinct_tables = len(set(color_tables))
    gct_unique = len({global_palette[i : i + 3] for i in range(0, len(global_palette) - 2, 3)}) if global_palette else 0
    return {
        "signature": data[:6].decode("ascii"),
        "width": width,
        "height": height,
        "globalColorTablePresent": bool(global_palette),
        "globalColorTableEntries": gct_entries,
        "globalColorTableUniqueColors": gct_unique,
        "colorTableCopies": len(color_tables),
        "distinctColorTables": distinct_tables,
        "allColorTablesIdentical": bool(global_palette) and distinct_tables == 1,
        "framesWithLocalColorTable": frames_with_local_table,
        "imageCount": frames,
        "graphicControlExtensions": gce_count,
        "netscapeLoop": loop,
        "extensions": sorted(extensions),
        "lzwMinCodeSizes": sorted(lzw_sizes),
        "framesThatAreDeltaSubrectangles": subrectangles,
        "trailerPresent": trailer,
        "paletteConsistencyNote": "Optimized delta frames may carry local color-table copies; all table copies must be byte-identical to the global color table.",
    }


def verify_gif(gif_path: Path, delays_ms: list[int]) -> tuple[dict, list[Image.Image]]:
    """Re-open the written GIF and verify the actual deliverable."""
    structure = scan_gif_palette_structure(gif_path)
    frames_decoded: list[Image.Image] = []
    durations: list[int] = []
    with Image.open(gif_path) as gif:
        fmt = gif.format
        size = gif.size
        n_frames = getattr(gif, "n_frames", 1)
        loop = gif.info.get("loop")
        animated = bool(getattr(gif, "is_animated", False))
        for i in range(n_frames):
            gif.seek(i)
            durations.append(int(gif.info.get("duration", 0)))
            frames_decoded.append(gif.convert("RGB").copy())
        version = gif.info.get("version")
    total_ms = sum(durations)
    delay_counts = {int(value): durations.count(value) for value in sorted(set(durations))}
    frame_count_key = f"frameCountIs{SPEC['frames']}"
    duration_key = f"totalDurationIs{SPEC['durationMs']}ms"
    structure_key = f"gifStructureHas{SPEC['frames']}Images"
    checks = {
        "formatIsGIF": fmt == "GIF",
        f"sizeIs{SPEC['width']}x{SPEC['height']}": size == (SPEC["width"], SPEC["height"]),
        frame_count_key: n_frames == SPEC["frames"],
        "isAnimated": animated,
        "loopIsForever": loop == 0,
        duration_key: total_ms == SPEC["durationMs"],
        "perFrameDurationsMatchRequested": durations == list(delays_ms),
        "singleSharedPalette": structure["allColorTablesIdentical"],
        structure_key: structure["imageCount"] == SPEC["frames"],
        "netscapeLoopIsForever": structure["netscapeLoop"] == 0,
        "allFramesDecoded": len(frames_decoded) == n_frames == SPEC["frames"],
    }
    result = {
        "format": fmt,
        "width": size[0],
        "height": size[1],
        "nFrames": n_frames,
        "isAnimated": animated,
        "loop": loop,
        "gifVersion": version.decode("ascii", errors="replace") if isinstance(version, (bytes, bytearray)) else version,
        "durationsMs": durations,
        "totalDurationMs": total_ms,
        "meanFrameDurationMs": round(total_ms / n_frames, 4) if n_frames else None,
        "effectiveFps": round(1000 * n_frames / total_ms, 4) if total_ms else None,
        "delayCountsMs": {str(k): v for k, v in delay_counts.items()},
        "uniqueDelayValuesMs": sorted(set(durations)),
        "paletteVariantCount": structure["distinctColorTables"],
        "singleSharedPalette": structure["allColorTablesIdentical"],
        "paletteTableColors": structure["globalColorTableEntries"],
        "paletteTableColorsUnique": structure["globalColorTableUniqueColors"],
        "paletteStructure": structure,
        "checks": checks,
        "gifBytes": gif_path.stat().st_size,
        "sha256": sha256_file(gif_path),
    }
    if not all(checks.values()):
        failed = [k for k, v in checks.items() if not v]
        raise RuntimeError(f"GIF verification failed: {', '.join(failed)}")
    return result, frames_decoded


def write_poster(frame_path: Path, poster_path: Path) -> dict:
    poster_path.parent.mkdir(parents=True, exist_ok=True)
    temp = poster_path.with_name(poster_path.name + f".{os.getpid()}.tmp")
    with Image.open(frame_path) as img:
        rgb = img.convert("RGB")
        if rgb.size != (SPEC["width"], SPEC["height"]):
            raise RuntimeError(f"Poster source is {rgb.size}, expected 960x540")
        rgb.save(temp, format="PNG", optimize=True)
    os.replace(temp, poster_path)
    with Image.open(poster_path) as check:
        ok_format = check.format == "PNG"
        ok_size = check.size == (960, 540)
        ok_mode = check.mode == "RGB"
    if not (ok_format and ok_size and ok_mode):
        raise RuntimeError(f"Poster verification failed: format={ok_format}, size={ok_size}, mode={ok_mode}")
    return {
        "path": str(poster_path.resolve()),
        "sourceFrame": frame_path.name,
        "format": "PNG",
        "width": 960,
        "height": 540,
        "mode": "RGB",
        "bytes": poster_path.stat().st_size,
        "sha256": sha256_file(poster_path),
    }


def load_font(size: int, bold: bool = False) -> ImageFont.ImageFont:
    fonts_dir = Path(os.environ.get("WINDIR", "C:/Windows")) / "Fonts"
    candidates = ["msyhbd.ttc", "msyh.ttc", "simhei.ttf"] if bold else ["msyh.ttc", "msyhbd.ttc", "simhei.ttf"]
    for name in candidates:
        path = fonts_dir / name
        if path.exists():
            try:
                return ImageFont.truetype(str(path), size)
            except Exception:
                continue
    return ImageFont.load_default()


def make_contact_sheet(gif_path: Path, pixels: list[Image.Image], out_path: Path, delays: list[int]) -> dict:
    frame_labels = []
    for nominal_s, label in KEYFRAME_TIMES:
        idx = min(SPEC["frames"] - 1, max(0, int(round(nominal_s * SPEC["fps"]))))
        frame_labels.append((nominal_s, label, idx, pixels[idx]))

    margin = 24
    gap = 16
    width = 960
    cell_w = (width - 2 * margin - gap) // 2
    thumb_h = int(round(cell_w * 9 / 16))
    header_h = 72
    label_h = 26
    row_gap = 14
    row_h = label_h + thumb_h
    rows = math.ceil(len(frame_labels) / 2)
    height = header_h + rows * row_h + max(0, rows - 1) * row_gap + 38
    sheet = Image.new("RGB", (width, height), (7, 11, 18))
    draw = ImageDraw.Draw(sheet)
    title_font = load_font(24, bold=True)
    sub_font = load_font(12)
    label_font = load_font(14, bold=True)
    meta_font = load_font(11)
    draw.text((margin, 16), ACTIVE_PROFILE["title"], font=title_font, fill=(236, 245, 255))
    draw.text(
        (margin, 48),
        f"帧源：最终 GIF 解码帧 · {SPEC['width']}×{SPEC['height']} · {SPEC['frames']} 帧 · 共 {sum(delays)} ms · 名义 {SPEC['fps']} fps · 真实运行数据 · 机制动画示意（非实时录屏）",
        font=sub_font, fill=(139, 164, 195),
    )
    for i, (nominal_s, label, idx, image) in enumerate(frame_labels):
        col = i % 2
        row = i // 2
        x = margin + col * (cell_w + gap)
        y = header_h + row * (row_h + row_gap)
        draw.text((x + 2, y), f"{nominal_s:04.1f}s · {label}", font=label_font, fill=(212, 231, 249))
        meta = f"frame_{idx:04d} · t={idx * 1000 / SPEC['fps']:.1f} ms"
        meta_w = draw.textlength(meta, font=meta_font)
        draw.text((x + cell_w - meta_w - 2, y + 4), meta, font=meta_font, fill=(111, 141, 177))
        thumb = image.resize((cell_w, thumb_h), Image.Resampling.LANCZOS)
        ty = y + label_h
        sheet.paste(thumb, (x, ty))
        draw.rounded_rectangle((x, ty, x + cell_w - 1, ty + thumb_h - 1), radius=8, outline=(49, 76, 108), width=1)
    footer = "生成：scripts/demo/assemble_showcase_motion_gif.py · 抽检帧从最终 GIF 解码，包含调色板量化结果"
    draw.text((margin, height - 25), footer, font=meta_font, fill=(98, 123, 155))
    out_path.parent.mkdir(parents=True, exist_ok=True)
    temp = out_path.with_name(out_path.name + f".{os.getpid()}.tmp.png")
    sheet.save(temp, format="PNG", optimize=True)
    os.replace(temp, out_path)
    return {
        "path": str(out_path.resolve()),
        "format": "PNG",
        "width": width,
        "height": height,
        "bytes": out_path.stat().st_size,
        "sha256": sha256_file(out_path),
        "rows": rows,
        "columns": 2,
        "source": "decoded frames from final GIF",
    }


def main(argv: list[str]) -> int:
    global ACTIVE_PROFILE_NAME, ACTIVE_PROFILE, SPEC, KEYFRAME_TIMES
    started = time.time()
    args = parse_args(argv)
    frames_dir = Path(args.frames).resolve()
    ACTIVE_PROFILE_NAME, ACTIVE_PROFILE = resolve_profile(args, frames_dir)
    SPEC = dict(ACTIVE_PROFILE["spec"])
    KEYFRAME_TIMES = list(ACTIVE_PROFILE["keyframes"])
    args.out = args.out or ACTIVE_PROFILE["default_out"]
    args.poster = args.poster or ACTIVE_PROFILE["default_poster"]
    if args.poster_frame is None:
        args.poster_frame = ACTIVE_PROFILE["poster_frame"]
    out_path = Path(args.out).resolve()
    poster_path = Path(args.poster).resolve()
    manifest_out = Path(args.manifest_out).resolve() if args.manifest_out else frames_dir.parent / "gif_manifest.json"
    log(f"[assemble] profile: {ACTIVE_PROFILE_NAME} · {SPEC['frames']} frames / {SPEC['durationMs']} ms / {SPEC['fps']} fps")
    if not (16 <= args.colors <= 256):
        raise RuntimeError("--colors must be between 16 and 256")
    if args.hard_max_bytes < args.max_bytes:
        raise RuntimeError("--hard-max-bytes must be >= --max-bytes")
    if not (0 <= args.poster_frame < SPEC["frames"]):
        raise RuntimeError(f"--poster-frame must be in [0, {SPEC['frames'] - 1}]")

    frame_paths = discover_frames(frames_dir)
    log(f"[assemble] frames: {frames_dir} ({len(frame_paths)} PNG files)")
    capture_manifest, capture_manifest_path = load_capture_manifest(args, frames_dir, frame_paths)

    # Validate source shape/mode once before heavy work.
    for path in frame_paths:
        with Image.open(path) as img:
            if img.format != "PNG" or img.size != (SPEC["width"], SPEC["height"]):
                raise RuntimeError(f"Bad source frame {path.name}: format={img.format}, size={img.size}")

    delays_cs = centisecond_delays(SPEC["frames"], SPEC["durationMs"])
    delays_ms = [value * 10 for value in delays_cs]
    if len(delays_ms) != SPEC["frames"] or sum(delays_ms) != SPEC["durationMs"]:
        raise RuntimeError(f"Delay construction bug: {len(delays_ms)} frames, {sum(delays_ms)} ms")

    palette_cols = 12
    palette_rows = math.ceil(len(frame_paths) / palette_cols)
    log(f"[assemble] building shared palette training sheet from all {SPEC['frames']} frames ({palette_cols}x{palette_rows} nearest-neighbor thumbnails)...")
    palette_sheet = build_palette_sheet(frame_paths)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    temp_gif = out_path.with_name(f".{out_path.stem}.{os.getpid()}.tmp.gif")
    candidates = [args.colors]
    if not args.no_auto_palette_reduction:
        for c in (224, 192, 160, 128, 96, 64, 48, 32):
            if c < args.colors and c not in candidates:
                candidates.append(c)
    attempts: list[dict] = []
    chosen_colors = None
    chosen_palette_img = None
    chosen_size = None
    try:
        for colors in candidates:
            t0 = time.time()
            log(f"[assemble] encoding candidate palette={colors} colors, dither=none, optimize=True...")
            size_bytes, palette_img = encode_gif(frame_paths, palette_sheet, colors, delays_ms, temp_gif)
            actual_colors = palette_unique_colors(palette_img)
            attempt = {
                "colors": colors,
                "actualPaletteColors": actual_colors,
                "gifBytes": size_bytes,
                "gifMB": round(size_bytes / 1_000_000, 3),
                "seconds": round(time.time() - t0, 2),
                "withinTargetBytes": size_bytes <= args.max_bytes,
            }
            attempts.append(attempt)
            log(f"[assemble]   -> {size_bytes:,} bytes ({size_bytes / 1_000_000:.3f} MB, {size_bytes / 1048576:.2f} MiB) in {attempt['seconds']} s")
            chosen_colors, chosen_palette_img, chosen_size = colors, palette_img, size_bytes
            if size_bytes <= args.max_bytes:
                break
            if size_bytes <= args.hard_max_bytes:
                log(f"[assemble]   above target {args.max_bytes:,} bytes; reducing palette colors (spec unchanged)")
            else:
                log(f"[assemble]   above hard limit {args.hard_max_bytes:,} bytes; trying a smaller palette")
        if chosen_size is None or chosen_colors is None or chosen_palette_img is None:
            raise RuntimeError("No GIF candidate was produced")
        if chosen_size > args.hard_max_bytes:
            raise RuntimeError(
                f"GIF is {chosen_size:,} bytes even at palette {chosen_colors}, above the hard limit {args.hard_max_bytes:,}. "
                "No output was replaced; reduce complexity or investigate encoding."
            )
        os.replace(temp_gif, out_path)
    finally:
        if temp_gif.exists():
            try:
                temp_gif.unlink()
            except OSError:
                pass

    log(f"[assemble] verifying written GIF (decode all {SPEC['frames']} frames, palette consistency, durations, loop)...")
    gif_stats, decoded_frames = verify_gif(out_path, delays_ms)
    gif_stats["gifMB"] = round(gif_stats["gifBytes"] / 1_000_000, 3)
    gif_stats["gifMiB"] = round(gif_stats["gifBytes"] / 1048576, 3)
    gif_stats["sizeWithinTarget"] = gif_stats["gifBytes"] <= args.max_bytes
    gif_stats["sizeWithinHardLimit"] = gif_stats["gifBytes"] <= args.hard_max_bytes

    poster_meta = write_poster(frame_paths[args.poster_frame], poster_path)
    poster_meta["frameIndex"] = args.poster_frame
    poster_meta["captureTimeMs"] = round(args.poster_frame * 1000 / SPEC["fps"], 3)
    poster_meta["note"] = (
        f"Held summary frame ({ACTIVE_PROFILE['poster_time_label']}) encoded losslessly from the source captured PNG; "
        "complete readable summary, not a blank or faded loop frame."
    )
    log(f"[assemble] poster: {poster_path} ({poster_meta['bytes']:,} bytes, frame {args.poster_frame}, t={poster_meta['captureTimeMs']} ms)")

    keyframes_info = []
    keyframes_dir = Path(args.keyframes_dir).resolve() if args.keyframes_dir else None
    if keyframes_dir is not None:
        keyframes_dir.mkdir(parents=True, exist_ok=True)
        for f in keyframes_dir.glob("frame_*_t*.png"):
            f.unlink()
        for nominal_s, label in KEYFRAME_TIMES:
            idx = min(SPEC["frames"] - 1, max(0, int(round(nominal_s * SPEC["fps"]))))
            file_name = f"frame_{idx:04d}_t{nominal_s:04.2f}s.png"
            out = keyframes_dir / file_name
            decoded_frames[idx].save(out, format="PNG", optimize=True)
            keyframes_info.append({
                "nominalTimeSeconds": nominal_s,
                "actualCaptureTimeMs": round(idx * 1000 / SPEC["fps"], 3),
                "frameIndex": idx,
                "label": label,
                "file": file_name,
                "bytes": out.stat().st_size,
                "source": "decoded from final GIF",
            })
        log(f"[assemble] keyframes exported: {keyframes_dir} ({len(keyframes_info)} PNG files, decoded from final GIF)")

    contact_meta = None
    if args.contact_sheet:
        contact_path = Path(args.contact_sheet).resolve()
        contact_meta = make_contact_sheet(out_path, decoded_frames, contact_path, delays_ms)
        log(f"[assemble] contact sheet: {contact_path} ({contact_meta['width']}x{contact_meta['height']}, {contact_meta['bytes']:,} bytes)")

    finished = datetime.now().astimezone()
    delay_counts_note = ", ".join(f"{delays_ms.count(d)} frames x {d} ms" for d in sorted(set(delays_ms)))
    manifest = {
        "schema": "bustub-ecommerce-motion-gif/1",
        "generatedAt": finished.isoformat(),
        "profile": ACTIVE_PROFILE_NAME,
        "dataRunId": capture_manifest.get("dataRunId") if capture_manifest else None,
        "page": {
            "path": capture_manifest.get("page", {}).get("path") if capture_manifest else None,
            "title": capture_manifest.get("page", {}).get("title") if capture_manifest else None,
        },
        "inputs": {
            "framesDir": str(frames_dir),
            "captureManifest": str(capture_manifest_path) if capture_manifest_path else None,
            "captureManifestSha256": sha256_file(capture_manifest_path) if capture_manifest_path else None,
            "factChecksPassed": capture_manifest.get("factChecksPassed") if capture_manifest else None,
            "framesHashed": len(frame_paths),
        },
        "spec": {
            "width": SPEC["width"],
            "height": SPEC["height"],
            "fpsNominal": SPEC["fps"],
            "durationMs": SPEC["durationMs"],
            "frames": SPEC["frames"],
            "loop": SPEC["loop"],
            "gifFrameDelaysMs": delays_ms,
        },
        "delays": {
            "uniqueDelaysMs": sorted(set(delays_ms)),
            "countsMs": {str(v): delays_ms.count(v) for v in sorted(set(delays_ms))},
            "totalMs": sum(delays_ms),
            "note": (
                f"GIF delay units are 10 ms. Delays use nearest-centisecond cumulative rounding: {delay_counts_note}; "
                f"total = {sum(delays_ms):,} ms (mean {sum(delays_ms) / len(delays_ms):.2f} ms = nominal {SPEC['fps']} fps). "
                f"Capture timestamps are i*1000/{SPEC['fps']} ms."
            ),
        },
        "palette": {
            "requestedMaxColors": args.colors,
            "chosenPaletteColors": chosen_colors,
            "paletteUniqueColors": palette_unique_colors(chosen_palette_img),
            "paletteTableColorsInGif": gif_stats.get("paletteTableColors"),
            "paletteTableColorsUniqueInGif": gif_stats.get("paletteTableColorsUnique"),
            "dither": "none",
            "method": f"Pillow MEDIANCUT global palette from {palette_cols}x{palette_rows} 240x135 nearest-neighbor thumbnails (all {SPEC['frames']} frames)",
            "sharedAcrossAllFrames": gif_stats["singleSharedPalette"],
            "autoReduction": {
                "enabled": not args.no_auto_palette_reduction,
                "attempts": attempts,
                "reduced": chosen_colors != args.colors,
            },
        },
        "output": {
            "gifPath": str(out_path),
            "posterPath": str(poster_path),
            "manifestPath": str(manifest_out),
            "gifBytes": gif_stats["gifBytes"],
            "gifMB": gif_stats["gifMB"],
            "gifMiB": gif_stats["gifMiB"],
            "gifSha256": gif_stats["sha256"],
            "posterSha256": poster_meta["sha256"],
            "keyframesDir": str(keyframes_dir) if keyframes_dir else None,
            "contactSheet": str(Path(args.contact_sheet).resolve()) if args.contact_sheet else None,
            "elapsedSeconds": round(time.time() - started, 2),
        },
        "gif": {k: v for k, v in gif_stats.items() if k not in ("durationsMs",)},
        "gifFrameDurationsMs": gif_stats["durationsMs"],
        "poster": poster_meta,
        "keyframes": keyframes_info,
        "contactSheet": contact_meta,
        "verification": {
            "allChecksPassed": all(gif_stats["checks"].values()) and gif_stats["sizeWithinHardLimit"],
            "checks": gif_stats["checks"],
            "sizeWithinTargetBytes": gif_stats["sizeWithinTarget"],
            "sizeWithinHardLimitBytes": gif_stats["sizeWithinHardLimit"],
            "targetBytes": args.max_bytes,
            "hardLimitBytes": args.hard_max_bytes,
            "verificationMethod": "Re-opened final GIF with Pillow; decoded all frames; compared per-frame durations list, loop, frame count, dimensions, palette variants; verified poster PNG format/size; source frame SHA256 matched capture manifest.",
        },
        "limitations": list(ACTIVE_PROFILE["limitations"]),
    }
    if manifest_out:
        manifest_out.parent.mkdir(parents=True, exist_ok=True)
        temp_manifest = manifest_out.with_name(manifest_out.name + f".{os.getpid()}.tmp")
        temp_manifest.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        os.replace(temp_manifest, manifest_out)
    decoded_frames.clear()

    summary = {
        "profile": ACTIVE_PROFILE_NAME,
        "gifPath": str(out_path),
        "posterPath": str(poster_path),
        "manifestPath": str(manifest_out) if manifest_out else None,
        "dataRunId": manifest["dataRunId"],
        "format": gif_stats["format"],
        "width": gif_stats["width"],
        "height": gif_stats["height"],
        "nFrames": gif_stats["nFrames"],
        "fpsNominal": SPEC["fps"],
        "meanFrameDurationMs": gif_stats["meanFrameDurationMs"],
        "totalDurationMs": gif_stats["totalDurationMs"],
        "loop": gif_stats["loop"],
        "uniqueDelayValuesMs": gif_stats["uniqueDelayValuesMs"],
        "delayCountsMs": gif_stats["delayCountsMs"],
        "gifBytes": gif_stats["gifBytes"],
        "gifMB": gif_stats["gifMB"],
        "gifMiB": gif_stats["gifMiB"],
        "paletteChosen": chosen_colors,
        "paletteAutoReductionAttempts": len(attempts),
        "paletteTableColorsUniqueInGif": gif_stats.get("paletteTableColorsUnique"),
        "singleSharedPalette": gif_stats["singleSharedPalette"],
        "sizeWithinTarget": gif_stats["sizeWithinTarget"],
        "sizeWithinHardLimit": gif_stats["sizeWithinHardLimit"],
        "posterBytes": poster_meta["bytes"],
        "posterFrameIndex": args.poster_frame,
        "posterCaptureTimeMs": poster_meta["captureTimeMs"],
        "gifSha256": gif_stats["sha256"],
        "posterSha256": poster_meta["sha256"],
        "keyframesExported": len(keyframes_info),
        "contactSheetPath": contact_meta["path"] if contact_meta else None,
        "elapsedSeconds": round(time.time() - started, 2),
        "allArtifactChecksPassed": manifest["verification"]["allChecksPassed"],
    }
    if not gif_stats["sizeWithinTarget"]:
        log(f"[assemble] WARN GIF exceeds target {args.max_bytes:,} bytes: {gif_stats['gifBytes']:,} bytes (within hard limit: {gif_stats['sizeWithinHardLimit']})")
    log("[assemble] OK")
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    try:
        raise SystemExit(main(sys.argv[1:]))
    except Exception as exc:
        sys.stderr.write(f"[assemble] FAILED: {exc}\n")
        raise SystemExit(1)
