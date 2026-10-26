#!/usr/bin/env python3
"""Serve static demo media with single-byte-range HTTP responses (stdlib only)."""

from __future__ import annotations

import argparse
import mimetypes
import os
from pathlib import Path
import re
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import unquote, urlsplit


def byte_range(value: str | None, size: int) -> tuple[int, int, bool]:
    """Return inclusive bounds; reject unsupported/malformed/unsatisfiable ranges."""
    if value is None:
        return 0, size - 1, False
    match = re.fullmatch(r"bytes=(\d*)-(\d*)", value.strip())
    if match is None or not any(match.groups()) or size == 0:
        raise ValueError("invalid or unsatisfiable single range")
    first_text, last_text = match.groups()
    if first_text:
        first = int(first_text)
        last = min(int(last_text), size - 1) if last_text else size - 1
        if first >= size or first > last:
            raise ValueError("range is outside file")
    else:
        suffix = int(last_text)
        if suffix == 0:
            raise ValueError("empty suffix")
        first, last = max(0, size - suffix), size - 1
    return first, last, True


def handler_for(root: Path) -> type[BaseHTTPRequestHandler]:
    class RangeHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        server_version = "MiniAVRangeDemo/1.0"

        def do_HEAD(self) -> None:
            self.serve(head_only=True)

        def do_GET(self) -> None:
            self.serve(head_only=False)

        def serve(self, head_only: bool) -> None:
            self.close_connection = True
            try:
                relative = unquote(urlsplit(self.path).path, errors="strict").lstrip("/")
                if "\x00" in relative or "\\" in relative or ":" in relative:
                    raise ValueError("invalid path")
                path = (root / relative).resolve()
                path.relative_to(root)
            except (UnicodeError, ValueError, OSError):
                self.send_error(400, "Invalid media path")
                return
            if not path.is_file():
                self.send_error(404, "Media file not found")
                return
            try:
                with path.open("rb") as media:
                    size = os.fstat(media.fileno()).st_size
                    ranges = self.headers.get_all("Range", [])
                    try:
                        if len(ranges) > 1:
                            raise ValueError("multiple Range headers")
                        first, last, partial = byte_range(ranges[0] if ranges else None, size)
                    except ValueError:
                        self.send_response(416)
                        self.send_header("Content-Range", f"bytes */{size}")
                        self.send_header("Content-Length", "0")
                        self.send_header("Connection", "close")
                        self.end_headers()
                        return
                    length = last - first + 1
                    self.send_response(206 if partial else 200)
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Length", str(length))
                    self.send_header("Content-Type", mimetypes.guess_type(path.name)[0]
                                     or "application/octet-stream")
                    self.send_header("Connection", "close")
                    if partial:
                        self.send_header("Content-Range", f"bytes {first}-{last}/{size}")
                    self.end_headers()
                    if not head_only:
                        media.seek(first)
                        remaining = length
                        while remaining:
                            block = media.read(min(64 * 1024, remaining))
                            if not block:
                                break  # Replacing/truncating files while serving is unsupported.
                            self.wfile.write(block)
                            remaining -= len(block)
            except (BrokenPipeError, ConnectionResetError, TimeoutError):
                pass  # A seek/Stop legitimately closes an in-flight request.
            except OSError as error:
                self.log_error("media I/O failed: %s", error)

    return RangeHandler


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", default="samples", help="static media directory")
    parser.add_argument("--bind", default="127.0.0.1", help="listen address (default: local only)")
    parser.add_argument("--port", type=int, default=8080, help="listen port; 0 chooses a free port")
    args = parser.parse_args()
    root = Path(args.directory).resolve()
    if not root.is_dir():
        parser.error(f"directory does not exist: {root}")
    if not 0 <= args.port <= 65535:
        parser.error("port must be in 0..65535")
    server = ThreadingHTTPServer((args.bind, args.port), handler_for(root))
    server.daemon_threads = True
    print(f"Serving static media from {root}", flush=True)
    print(f"URL base: http://{args.bind}:{server.server_port}/", flush=True)
    print("Stop with Ctrl+C. Files must remain unchanged during playback.", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
