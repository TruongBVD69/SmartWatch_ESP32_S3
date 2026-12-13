"""Private YouTube search and AVI conversion relay for SmartWatch."""

import hashlib
from collections import OrderedDict
from functools import lru_cache
import hmac
import html
from io import BytesIO
import json
from itertools import chain
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from tempfile import TemporaryDirectory
import threading
import time
from urllib.parse import parse_qs, urlencode, urlsplit
from urllib.request import urlopen

from PIL import Image


VIDEO_ID = re.compile(r"[A-Za-z0-9_-]{11}\Z")
MAX_DURATION = 12 * 60 * 60
PREVIOUS_SEARCH_DURATION = 600
SEARCH_CANDIDATES = 40
SEARCH_RESULTS = 8
MAX_LEGACY_DURATION = 180
MAX_AVI_BYTES = 64 * 1024 * 1024
MAX_SOURCE_BYTES = 96 * 1024 * 1024
MAX_JPEG_BYTES = 60 * 1024
PCM_PER_FRAME = 1600
STREAM_FPS = 20
STREAM_BATCH_FRAMES = 4
STREAM_JPEG_BUDGET = 1850
STREAM_HIGH_JPEG_BUDGET = 2700
STREAM_JPEG_BURST = 24 * 1024
STREAM_AUDIO_ONLY = b"\xfe\xff\xff\xff"
STREAM_WIDTH = 320
STREAM_HEIGHT = 200
RAW_FRAME_BYTES = STREAM_WIDTH * STREAM_HEIGHT * 3
VIDEO_FILTER = ("scale=320:200:force_original_aspect_ratio=decrease:force_divisible_by=2,"
                "pad=320:200:(ow-iw)/2:(oh-ih)/2,fps=20")


def secret_free_env():
    env = os.environ.copy()
    env.pop("YOUTUBE_DATA_API_KEY", None)
    env.pop("SMARTWATCH_YOUTUBE_RELAY_TOKEN", None)
    return env


def search_items(query, api_key, downloader):
    if not api_key:
        response = subprocess.run([
            downloader, "--ignore-config", "--flat-playlist", "--dump-single-json",
            "--socket-timeout", "8", "--retries", "0", "--", f"ytsearch{SEARCH_CANDIDATES}:{query}",
        ], timeout=15, check=True, env=secret_free_env(),
            capture_output=True, encoding="utf-8")
        for video in json.loads(response.stdout).get("entries", []):
            if video:
                yield (video.get("id", ""), video.get("title", ""), video.get("duration"),
                       video.get("channel") or video.get("uploader") or "")
        return
    params = urlencode({
        "part": "snippet",
        "type": "video",
        "maxResults": SEARCH_CANDIDATES,
        "q": query,
        "key": api_key,
    })
    url = "https://youtube.googleapis.com/youtube/v3/search?" + params
    with urlopen(url, timeout=10) as response:
        payload = json.load(response)
    items = payload.get("items", [])
    ids = [item.get("id", {}).get("videoId", "") for item in items]
    ids = [video_id for video_id in ids if VIDEO_ID.fullmatch(video_id or "")]
    if not ids:
        return
    details_params = urlencode({"part": "contentDetails", "id": ",".join(ids), "key": api_key})
    with urlopen("https://youtube.googleapis.com/youtube/v3/videos?" + details_params, timeout=5) as response:
        details = json.load(response).get("items", [])
    durations = {item["id"]: duration_seconds(item.get("contentDetails", {}).get("duration", ""))
                 for item in details}
    for item in items:
        snippet = item.get("snippet", {})
        video_id = item.get("id", {}).get("videoId", "")
        if snippet.get("liveBroadcastContent") == "none" and video_id in durations:
            yield video_id, snippet["title"], durations[video_id], snippet.get("channelTitle", "")


def duration_seconds(value):
    match = re.fullmatch(r"PT(?:(\d+)H)?(?:(\d+)M)?(?:(\d+)S)?", value)
    if not match:
        return 0
    hours, minutes, seconds = (int(part or 0) for part in match.groups())
    return 3600 * hours + 60 * minutes + seconds


def field_text(value, limit):
    text = " ".join(html.unescape(value or "").split()).replace("\x00", "")
    return text.encode("utf-8")[:limit].decode("utf-8", "ignore")


def search_rows(query, api_key, downloader, rich, max_duration, limit):
    rows = []
    seen = set()
    for video_id, raw_title, duration, channel in search_items(query, api_key, downloader):
        if not VIDEO_ID.fullmatch(video_id or "") or video_id in seen:
            continue
        if duration is None or not 0 < duration <= max_duration:
            continue
        seen.add(video_id)
        title = field_text(raw_title, 190) or video_id
        if rich:
            rows.append(f"{video_id}\t{int(duration)}\t{field_text(channel, 94)}\t{title}\n")
        else:
            rows.append(f"{video_id}\t{title}\n")
        if len(rows) == limit:
            break
    return rows


def youtube_search(query, api_key, downloader=None, rich=False):
    rows = search_rows(query, api_key, downloader, rich, PREVIOUS_SEARCH_DURATION, SEARCH_RESULTS)
    return "".join(rows).encode("utf-8")


def convert_video(video_id, target, downloader, ffmpeg):
    child_env = secret_free_env()
    js_runtime = ["--js-runtimes", "node"] if shutil.which("node") else []
    with TemporaryDirectory(dir=target.parent) as directory:
        work = Path(directory)
        url = f"https://www.youtube.com/watch?v={video_id}"
        subprocess.run([
            downloader, "--ignore-config", "--no-playlist", "--no-progress", *js_runtime,
            "--max-filesize", str(MAX_SOURCE_BYTES), "--socket-timeout", "10",
            "--retries", "1", "--match-filter", f"duration <= {MAX_LEGACY_DURATION} & !is_live",
            "-f", "b[height<=480]/b", "-o", str(work / "source.%(ext)s"), "--", url,
        ], timeout=100, check=True, env=child_env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        source = next(work.glob("source.*"), None)
        if source is None or source.suffix == ".part" or source.stat().st_size > MAX_SOURCE_BYTES:
            raise ValueError("No supported source")
        output = work / "watch.avi"
        subprocess.run([
            ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error",
            "-i", str(source), "-map", "0:v:0", "-map", "0:a:0",
            "-t", str(MAX_LEGACY_DURATION),
            "-vf", VIDEO_FILTER,
            "-c:v", "mjpeg", "-pix_fmt", "yuvj420p", "-q:v", "7",
            "-ac", "1", "-ar", "16000", "-c:a", "pcm_s16le",
            str(output),
        ], timeout=70, check=True, env=child_env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if not 12 < output.stat().st_size <= MAX_AVI_BYTES:
            raise ValueError("AVI exceeds watch limits")
        output.replace(target)


class SharpEncoder:
    def __init__(self):
        self.credit = STREAM_HIGH_JPEG_BUDGET
        self.quality = 48

    def encode(self, pixels):
        self.credit = min(self.credit + STREAM_HIGH_JPEG_BUDGET, STREAM_JPEG_BURST)
        target = min(self.credit, STREAM_HIGH_JPEG_BUDGET + 500)
        image = Image.frombytes("RGB", (STREAM_WIDTH, STREAM_HEIGHT), pixels, "raw", "BGR")
        quality = min(self.quality + 3, 84)
        while True:
            output = BytesIO()
            image.save(output, format="JPEG", quality=quality, optimize=True, subsampling=2)
            if output.tell() <= target:
                self.credit -= output.tell()
                self.quality = quality
                return output.getvalue()
            if quality == 5:
                self.quality = quality
                return b""
            quality = max(5, min(quality - 3, int(quality * target / output.tell())))

    def packet(self, pixels, pcm):
        frame = self.encode(pixels)
        return (struct.pack("<I", len(frame)) + frame if frame else STREAM_AUDIO_ONLY) + pcm


def stream_packets(source, raw_video=False):
    """Read FFmpeg's non-seekable AVI pipe and pair each frame with 50 ms of PCM."""
    if source.read(12) != b"RIFF\xff\xff\xff\xffAVI ":
        raise ValueError("Invalid streaming AVI header")
    pictures = []
    pcm = bytearray()
    in_movie = False
    encoder = SharpEncoder() if raw_video else None
    while header := source.read(8):
        if len(header) != 8:
            raise ValueError("Truncated streaming AVI chunk")
        kind, size = struct.unpack("<4sI", header)
        if kind in (b"LIST", b"RIFF"):
            list_type = source.read(4)
            if len(list_type) != 4:
                raise ValueError("Truncated AVI list")
            in_movie |= list_type == b"movi"
            continue
        if size > 256 * 1024:
            raise ValueError("Oversized streaming AVI chunk")
        padded = size + size % 2
        data = source.read(padded)
        if len(data) != padded:
            raise ValueError("Truncated AVI payload")
        if not in_movie:
            continue
        if kind in (b"00dc", b"00db"):
            if raw_video and size != RAW_FRAME_BYTES:
                raise ValueError("Unexpected raw frame size")
            if not raw_video and (not 4 <= size <= MAX_JPEG_BYTES or not data.startswith(b"\xff\xd8")):
                raise ValueError("Frame exceeds watch JPEG limits")
            pictures.append(data[:size])
        elif kind == b"01wb":
            pcm.extend(data[:size])
        while pictures and len(pcm) >= PCM_PER_FRAME:
            frame = pictures.pop(0)
            audio = pcm[:PCM_PER_FRAME]
            yield encoder.packet(frame, audio) if encoder else struct.pack("<I", len(frame)) + frame + audio
            del pcm[:PCM_PER_FRAME]
        if len(pictures) > 40 or len(pcm) > PCM_PER_FRAME * 40:
            raise ValueError("Audio and video tracks are too far apart")
    if not in_movie or len(pictures) > 1:
        raise ValueError("Incomplete streaming AVI")
    if pictures:
        frame = pictures[0]
        audio = pcm.ljust(PCM_PER_FRAME, b"\0")
        yield encoder.packet(frame, audio) if encoder else struct.pack("<I", len(frame)) + frame + audio


def ffmpeg_source(media, start_s, quick_probe=True):
    url = media.get("url", "")
    if urlsplit(url).scheme != "https":
        raise ValueError("No HTTPS source")
    options = ["-rw_timeout", "6000000"]
    if media.get("protocol") == "m3u8_native":
        options.extend(["-seg_max_retry", "2"])
        if quick_probe:
            options.extend(["-probesize", "131072", "-analyzeduration", "450000"])
    headers = "".join(f"{key}: {value}\r\n" for key, value in media.get("http_headers", {}).items())
    if headers:
        options.extend(["-headers", headers])
    if start_s:
        options.extend(["-ss", str(start_s)])
    return options + ["-i", url]


def hls_sources(media, high_quality):
    variants = [item for item in media.get("formats", []) if item.get("protocol") == "m3u8_native"]
    limit = 480 if high_quality else 360
    pictures = [item for item in variants if 0 < (item.get("height") or 0) <= limit and
                (item.get("vcodec") or "").startswith("avc1")]
    sound = [item for item in variants if item.get("vcodec") == "none" and not item.get("height")]
    if pictures and sound:
        return (max(pictures, key=lambda item: item["height"]),
                max(sound, key=lambda item: item.get("tbr") or 0))
    return None


@lru_cache(maxsize=12)
def source_metadata(download_args, watch_url, _refresh_window):
    info = subprocess.run([*download_args, "--retries", "1", "-J", "--", watch_url],
                          timeout=18, check=True, env=secret_free_env(),
                          capture_output=True, encoding="utf-8")
    return json.loads(info.stdout)


def live_video(video_id, downloader, ffmpeg, limited=False, start_s=0, high_quality=False):
    env = secret_free_env()
    js_runtime = ["--js-runtimes", "node"] if shutil.which("node") else []
    watch_url = f"https://www.youtube.com/watch?v={video_id}"
    download_args = [
        downloader, "--ignore-config", "--no-playlist", *js_runtime,
        "--socket-timeout", "8", "--retries", "0", "-f", "b[height<=480]/b",
    ]
    media = source_metadata(tuple(download_args), watch_url, int(time.monotonic() // 180))
    if media.get("is_live") or not 0 < (media.get("duration") or 0) <= MAX_DURATION:
        raise ValueError("Video duration exceeds stream limit")
    yield int(media["duration"])
    if start_s >= int(media["duration"]):
        raise ValueError("Seek position is outside source duration")
    base = [ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error"]
    encoding = (["-c:v", "rawvideo", "-pix_fmt", "bgr24", "-threads:v", "1"] if high_quality else
                ["-c:v", "mjpeg", "-pix_fmt", "yuvj420p", "-q:v", "24" if limited else "16"])
    output = [
        "-vf", VIDEO_FILTER, *encoding,
        "-ac", "1", "-ar", "16000", "-af", "apad", "-shortest", "-c:a", "pcm_s16le",
        "-flush_packets", "1", "-f", "avi", "pipe:1",
    ]
    sources = hls_sources(media, high_quality) if start_s or high_quality else None
    candidates = []
    if sources:
        picture, sound = sources
        for quick in (True, False):
            candidates.append(ffmpeg_source(picture, start_s, quick) + ffmpeg_source(sound, start_s, quick) +
                              ["-map", "0:v:0", "-map", "1:a:0"])
    candidates.append(ffmpeg_source(media, start_s) + ["-map", "0:v:0", "-map", "0:a:0"])
    for options in candidates:
        direct = ffmpeg_packets(base + options + output, env, raw_video=high_quality)
        try:
            first = next(direct)
        except (OSError, ValueError, subprocess.SubprocessError, StopIteration):
            direct.close()
        else:
            try:
                yield first
                yield from direct
            finally:
                direct.close()
            return

    if start_s:
        raise ValueError("This source does not support seeking")
    print(f"YouTube {video_id}: retrying source through yt-dlp", flush=True)
    with subprocess.Popen(download_args + ["--no-progress", "-o", "-", "--", watch_url],
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env) as source:
        try:
            yield from ffmpeg_packets(base + ["-i", "pipe:0", "-map", "0:v:0", "-map", "0:a:0"] +
                                      output, env, source, raw_video=high_quality)
        finally:
            if source.poll() is None:
                source.kill()


def ffmpeg_packets(args, env, source=None, raw_video=False):
    with subprocess.Popen(args, stdin=source.stdout if source else None,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env) as process:
        if source:
            source.stdout.close()
        try:
            yield from stream_packets(process.stdout, raw_video=raw_video)
            if process.wait(timeout=5):
                raise ValueError("Video conversion failed")
        finally:
            if process.poll() is None:
                process.kill()


def limit_video_bytes(packets, jpeg_budget):
    """Keep the PCM clock continuous while spending a bounded budget on JPEGs."""
    budget = STREAM_JPEG_BURST
    for packet in packets:
        jpeg_bytes = len(packet) - 4 - PCM_PER_FRAME
        budget = min(budget + jpeg_budget, STREAM_JPEG_BURST)
        if jpeg_bytes <= budget:
            budget -= jpeg_bytes
            yield packet
        else:
            yield STREAM_AUDIO_ONLY + packet[-PCM_PER_FRAME:]


class Relay:
    def __init__(self, token, api_key, target, converter, downloader=None, streamer=None):
        self.token_hash = hashlib.sha256(f"Bearer {token}".encode()).digest()
        self.api_key = api_key
        self.target = target
        self.converter = converter
        self.downloader = downloader
        self.streamer = streamer
        self.live_slot = threading.BoundedSemaphore(1)
        self.live_connection = None
        self.search_cache = OrderedDict()
        self.lock = threading.Lock()
        self.current = None
        self.state = None
        self.readers = 0
        self.updated = 0.0

    def accepts(self, authorization):
        actual = hashlib.sha256(authorization.encode()).digest()
        return hmac.compare_digest(self.token_hash, actual)

    def search_page(self, query, page):
        with self.lock:
            cached = self.search_cache.get(query)
            if cached:
                self.search_cache.move_to_end(query)
        if cached and (page or time.monotonic() - cached[0] < 90):
            rows = cached[1]
        else:
            if page:
                return None
            rows = search_rows(query, self.api_key, self.downloader, True, MAX_DURATION, SEARCH_CANDIDATES)
            with self.lock:
                self.search_cache[query] = (time.monotonic(), rows)
                self.search_cache.move_to_end(query)
                if len(self.search_cache) > 8:
                    self.search_cache.popitem(last=False)
        start = page * SEARCH_RESULTS
        end = start + SEARCH_RESULTS
        return (f"@more\t{int(end < len(rows))}\n" + "".join(rows[start:end])).encode("utf-8")

    def prepare(self, video_id):
        with self.lock:
            if video_id == self.current:
                if self.state == 200:
                    file = self.target.open("rb")
                    self.readers += 1
                    return 200, file
                if self.state != 422 or time.monotonic() - self.updated < 30:
                    return self.state, None
            if self.state == 202 or self.readers:
                return 202, None
            self.current, self.state = video_id, 202
            threading.Thread(target=self._convert, args=(video_id,), daemon=True).start()
            return 202, None

    def _convert(self, video_id):
        try:
            self.converter(video_id, self.target)
            status = 200
        except (OSError, subprocess.SubprocessError, ValueError):
            status = 422
        with self.lock:
            self.state = status
            self.updated = time.monotonic()

    def close_video(self, file):
        with self.lock:
            file.close()
            self.readers -= 1


class RequestHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def setup(self):
        super().setup()
        self.connection.settimeout(15)

    def log_message(self, *_):
        pass

    def reply(self, status, body=b"", content_type="text/plain; charset=utf-8"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self):
        try:
            self.dispatch()
        except (BrokenPipeError, ConnectionResetError, socket.timeout):
            pass

    def send_chunk(self, data):
        self.wfile.write(f"{len(data):X}\r\n".encode("ascii") + data + b"\r\n")

    def stream_video(self, relay, video_id, limited, start_s, high_quality, replace):
        if replace:
            with relay.lock:
                if relay.live_connection:
                    try:
                        relay.live_connection.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
        if not relay.live_slot.acquire(timeout=5 if replace else 0):
            self.reply(503)
            return
        with relay.lock:
            relay.live_connection = self.connection
        packets = relay.streamer(video_id, limited, start_s, high_quality)
        packet_count = 0
        try:
            self.close_connection = True
            self.connection.settimeout(120)
            try:
                duration = next(packets)
                first = next(packets)
            except (OSError, ValueError, subprocess.SubprocessError, StopIteration) as error:
                print(f"YouTube {video_id}: source failed before first frame ({type(error).__name__})",
                      flush=True)
                self.reply(422, b"Video source unavailable")
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("X-SmartWatch-Duration", str(duration))
            self.send_header("X-SmartWatch-Start", str(start_s))
            self.send_header("Cache-Control", "no-store, no-transform")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Connection", "close")
            self.end_headers()
            batch = [b"SWV1"]
            stream = chain((first,), packets)
            if limited and not high_quality:
                stream = limit_video_bytes(stream, STREAM_JPEG_BUDGET)
            for packet in stream:
                packet_count += 1
                batch.append(packet)
                if len(batch) >= STREAM_BATCH_FRAMES:
                    self.send_chunk(b"".join(batch))
                    batch.clear()
            if batch:
                self.send_chunk(b"".join(batch))
            if packet_count + 3 * STREAM_FPS < (duration - start_s) * STREAM_FPS:
                print(f"YouTube {video_id}: source stopped early at start={start_s}s packets={packet_count}",
                      flush=True)
                self.send_chunk(b"\xff" * 4)
                self.send_chunk(b"")
                return
            self.send_chunk(b"\0" * 4)
            self.send_chunk(b"")
        except (BrokenPipeError, ConnectionResetError, socket.timeout):
            pass
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            print(f"YouTube {video_id}: stream interrupted at start={start_s}s packets={packet_count} "
                  f"({type(error).__name__})", flush=True)
            try:
                self.send_chunk(b"\xff" * 4)
                self.send_chunk(b"")
            except OSError:
                pass
        finally:
            try:
                packets.close()
            finally:
                with relay.lock:
                    relay.live_connection = None
                relay.live_slot.release()

    def dispatch(self):
        relay = self.server.relay
        if not relay.accepts(self.headers.get("Authorization", "")):
            self.reply(401)
            return
        request = urlsplit(self.path)
        if len(request.query) > 400:
            self.reply(400)
            return
        params = parse_qs(request.query)
        if request.path == "/api/youtube/search":
            query = params.get("q", [""])[0].strip()
            if not query or len(query.encode("utf-8")) > 120:
                self.reply(400)
                return
            try:
                if params.get("v") == ["3"]:
                    page = params.get("page", ["0"])[0]
                    if len(page) != 1 or page not in "0123456789" or int(page) * SEARCH_RESULTS >= SEARCH_CANDIDATES:
                        self.reply(400)
                        return
                    rows = relay.search_page(query, int(page))
                    if rows is None:
                        self.reply(409, b"Search again to restart pagination")
                        return
                else:
                    rows = youtube_search(query, relay.api_key, relay.downloader, params.get("v") == ["2"])
            except (OSError, ValueError, KeyError, subprocess.SubprocessError):
                self.reply(502)
                return
            self.reply(200, rows)
        elif request.path == "/api/youtube/thumbnail":
            video_id = params.get("id", [""])[0]
            if not VIDEO_ID.fullmatch(video_id):
                self.reply(400)
                return
            try:
                with urlopen(f"https://i.ytimg.com/vi/{video_id}/default.jpg", timeout=4) as image:
                    thumbnail = image.read(16385)
                if not thumbnail.startswith(b"\xff\xd8") or len(thumbnail) > 16384:
                    raise ValueError("Thumbnail size or format is invalid")
            except (OSError, ValueError):
                self.reply(502)
                return
            self.reply(200, thumbnail, "image/jpeg")
        elif request.path == "/api/youtube/stream":
            video_id = params.get("id", [""])[0]
            if not VIDEO_ID.fullmatch(video_id):
                self.reply(400)
                return
            start = params.get("start", ["0"])[0]
            quality = params.get("quality", ["low"])[0]
            if not re.fullmatch(r"[0-9]{1,5}", start) or int(start) >= MAX_DURATION or quality not in ("low", "high"):
                self.reply(400)
                return
            self.stream_video(relay, video_id, params.get("v") == ["2"], int(start),
                              quality == "high", "start" in params)
        elif request.path == "/api/youtube/video":
            video_id = params.get("id", [""])[0]
            if not VIDEO_ID.fullmatch(video_id):
                self.reply(400)
                return
            status, file = relay.prepare(video_id)
            if file is None:
                self.reply(status)
                return
            try:
                self.send_response(200)
                self.send_header("Content-Type", "video/x-msvideo")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(os.fstat(file.fileno()).st_size))
                self.end_headers()
                shutil.copyfileobj(file, self.wfile, length=32768)
            finally:
                relay.close_video(file)
        else:
            self.reply(404)


def main():
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    api_key = os.environ.get("YOUTUBE_DATA_API_KEY")
    token = os.environ.get("SMARTWATCH_YOUTUBE_RELAY_TOKEN")
    downloader, ffmpeg = shutil.which("yt-dlp"), shutil.which("ffmpeg")
    if not token or len(token) < 24:
        parser.error("Set a private SMARTWATCH_YOUTUBE_RELAY_TOKEN (24+ characters)")
    if not downloader or not ffmpeg:
        parser.error("Put yt-dlp and ffmpeg on PATH")
    with TemporaryDirectory(prefix="smartwatch-youtube-") as directory:
        target = Path(directory) / "watch.avi"
        with ThreadingHTTPServer(("127.0.0.1", args.port), RequestHandler) as server:
            server.relay = Relay(token, api_key, target,
                                 lambda video_id, path: convert_video(video_id, path, downloader, ffmpeg),
                                 downloader,
                                 lambda video_id, limited, start_s, high_quality:
                                 live_video(video_id, downloader, ffmpeg, limited, start_s, high_quality))
            print(f"SmartWatch YouTube relay listening on 127.0.0.1:{args.port}", flush=True)
            server.serve_forever()


if __name__ == "__main__":
    main()
