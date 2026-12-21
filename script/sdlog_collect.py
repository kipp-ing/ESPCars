#!/usr/bin/env python3
"""Pull sealed sd_logger chunks off a device (docs/sdlog-collection-design.md §5).

The sibling of ``script/sdlog.py``: that one reads a card you carried to your
desk, this one fetches the card's chunks over WiFi while the car stays where it
is. It runs on a Mac, never on the ECU — the design puts retries, credentials,
dedup and the archive on the machine with a filesystem and a debugger, and
leaves the ECU owning only "which chunks exist and what state are they in".

    ┌──────── device (ESP32-C6) ────────┐          ┌──── this script ────┐
    │ GET  /sdlog/index   sealed chunks │ ───────▶ │ index               │
    │ GET  /sdlog/f/<n>   bytes, Range  │ ───────▶ │ fetch, resume       │
    │                                   │          │ verify (sdlog.py)   │
    │ POST /sdlog/done/<n> SEALED→.UPL  │ ◀─────── │ confirm             │
    └───────────────────────────────────┘          └─────────────────────┘

THE ORDERING IS THE WHOLE DESIGN, AND ONLY ONE ORDER IS SAFE

    serve bytes  →  verify locally  →  confirm  →  (device renames to .UPL)

A confirm is a licence to delete. Sending one before the bytes are on local disk
*and* parse-checked means a chunk that never arrived becomes deletable, which is
the one failure mode that loses data permanently instead of merely costing a
retry. A crash anywhere in that window re-serves the chunk; that is correct and
cheap, because the puller dedups on ``(device, seq)``.

A FILENAME IS NOT AN IDENTITY, AND THAT IS THE SHARP EDGE OF THIS TOOL

``seq`` is monotonic per *card*, not per device: `sd_logger.cpp` rescans it on
every remount, commented "the card may be a different one", and the scan starts
at 0 on a fresh or reformatted card. So ``L0000431.LOG`` in the archive and
``L0000431.LOG`` in today's index can be two unrelated files, and the format
carries no boot id to tell them apart (design §10.2, deferred). Two paths would
otherwise trust the name alone, and both end in a confirm — which is to say in a
deletion:

    already have it?    The dedup skip. Before confirming a chunk it did not
                        fetch this run, the collector re-proves the archived copy
                        *is* the offered one: same length as the index says, still
                        parses, same seq inside, and its first bytes match the
                        device's own first bytes (one ~256 B request, not the
                        chunk). Any disagreement is reported and nothing is
                        confirmed — neither copy is worth destroying for tidiness.

    resume a partial?   A ``.part`` that outlived a run is bytes of unknown
                        provenance. Before continuing one, the collector checks
                        the head the same way and compares the ~256 B under the
                        seam against what the device sends back, so a resume can
                        never splice the front of one file onto the tail of
                        another — a hybrid that parses clean, verifies clean, and
                        is neither file. A partial that fails either check is
                        deleted and the chunk is fetched whole.

Both are windows, not digests: the format offers no per-chunk hash, so a device
that re-created a file with the same seq, the same length, the same first 256
bytes *and* the same bytes under the seam would still slip through. Closing that
completely needs §10.2's boot id (or a digest in the index), which is a format
decision, not a collector one.

WHAT IS DELIBERATE HERE

    resume, not restart     A dropped connection resumes at the byte offset with
                            an HTTP ``Range`` request. Car WiFi drops mid-chunk
                            as a matter of course; restarting a 4 MB chunk each
                            time is how a collection run fails to converge.

    pin local HTTP addresses  macOS mDNS can wait seconds for an unanswered
                            AAAA query on each new connection. For direct HTTP
                            to a .local name, try IPv4 first and reuse the address
                            for the pull while keeping the original HTTP Host.
                            A connection failure makes the next attempt resolve
                            again. Use --no-pin for name-based connections.

    time-based Range slices  Issue #304: status and chunk data share one httpd
                            task, so status typically waits about one slice.
                            Slices target one second by default. The collector
                            starts at 64 KiB, then adjusts within 32–512 KiB
                            using smoothed throughput that includes request
                            latency. Fixed byte sizes can block status on slow
                            links or spend too much time on request round trips.
                            Resume still checks the head and seam. Set a fixed
                            size or choose 0 for the original unsliced requests.

    dedup on (device, seq)  A re-served chunk is neither stored twice nor fetched
                            twice — the second cost is the one that matters over
                            WiFi. Only the identity windows above cross the wire
                            again.

    a vanished device       is the normal case, not an error. The car drove away.
                            Retry with backoff, report, exit non-zero, and leave
                            every partial in place for the next run.

    a 5xx is a stumble      §5a budgets ~10 KB of heap for the httpd on a chip
                            §9.3 calls heap-bound, so "500, ask again in a
                            second" is the most likely thing a busy ECU says —
                            on the index as much as on a chunk. A 4xx is an
                            answer and is taken as one.

    verification is reused  ``sdlog.py``'s parser decides whether a chunk is
                            intact. A second, subtly different parser here would
                            be a way to confirm a chunk the real reader rejects.

    a broken index entry    is skipped and reported, never raised. The wire keys
                            are the other half of a contract with the device's
                            httpd; a missing or null field must cost one chunk,
                            not the whole run and a traceback.

TWO PLACES THE OBVIOUS BEHAVIOUR IS THE WRONG ONE, AND WHY

    a short body is not an HTTP error. The device promises a ``Content-Length``
    and then the car drives out of range; the socket simply ends. There is no
    status code for that, so this counts bytes itself and treats "fewer than
    promised" as the failed attempt — see :meth:`Collector._download`.

    a *complete* transfer that fails verification is never retried. The device
    delivered every byte it promised, so asking again returns the same bytes.
    The partial is deleted (keeping it would make the next run resume *past* the
    bad bytes and never heal) and the chunk is left for a later run.

Usage:
    script/sdlog_collect.py pull http://mr-orange.local:8080 --into ~/logs
    script/sdlog_collect.py pull <url> --into <dir> --device mr-orange
    script/sdlog_collect.py pull <url> --into <dir> --retries 1 --backoff 0
    script/sdlog_collect.py index http://mr-orange.local:8080
    script/sdlog_collect.py pull <relay-url> --into <dir> --token-file <file>

Archive layout: ``<into>/<device>/L0000433.LOG``, with an in-flight transfer at
``<into>/<device>/L0000433.LOG.part`` — a partial is never given the final name,
so anything without ``.part`` is complete and verified.

Exit status (docs/sdlog-fleet-spec.md §2 — an unattended caller acts on it):

    0   everything listed was collected and confirmed (an empty index too)
    1   a defect: a chunk failed verification, an archived copy is a different
        file, an index entry is broken, or the device refused a request
    2   usage error (argparse's, never this tool's own)
    3   wrong target: something answered at the URL, but not the sd_logger
        device asked for (a 4xx or non-JSON index, or a name other than --expect)
    74  the local archive could not be written (EX_IOERR); the pass stopped
    75  only the network failed (EX_TEMPFAIL): the device is not there, or the
        pass was cut short by transport alone. Partials stay; run again later.
    77  refused (EX_NOPERM): the URL answered 401 or 403. The pass stopped at
        that answer; a Home Assistant relay counts each one as a failed login.

The most severe applies: 77 > 74 > 3 > 1 > 75 > 0.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable, Iterator
from contextlib import suppress
from dataclasses import dataclass, field
import hashlib
import http.client
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import socket
import sys
import time
import urllib.error
from urllib.parse import quote, urlparse
import urllib.request


# script/ is a tool directory, not a package, so the reader is loaded by path —
# the same dance tests/sd_logger/test_sdlog_reader.py does, and for the same
# reason (@dataclass resolves its defining module out of sys.modules).
def _load_reader():
    if "sdlog" in sys.modules:
        return sys.modules["sdlog"]
    spec = importlib.util.spec_from_file_location(
        "sdlog", Path(__file__).parent / "sdlog.py"
    )
    module = importlib.util.module_from_spec(spec)
    sys.modules["sdlog"] = module
    spec.loader.exec_module(module)
    return module


sdlog = _load_reader()

DEFAULT_TIMEOUT = 10.0
DEFAULT_SLICE_SECONDS = 1.0
INITIAL_SLICE_BYTES = 64 * 1024
MIN_SLICE_BYTES = 32 * 1024
MAX_SLICE_BYTES = 512 * 1024
DEFAULT_RETRIES = 4  # attempts per chunk per run, not retries *after* the first
DEFAULT_BACKOFF = 0.5  # seconds before the second attempt; grows from there
PART_SUFFIX = ".part"
# A chunk torn on the card (no #close) is taken after two equal full fetches
# (sdlog-fleet-spec.md C11–C15). Its bytes wait as a candidate between runs; once
# accepted, a `.torn` sidecar next to the archived file says so to every reader.
CANDIDATE_SUFFIX = ".torn-candidate"
TORN_SUFFIX = ".torn"
TORN_MAX_SIGHTINGS = 3

# One read from the socket. Big enough that a 4 MB chunk is not a syscall storm,
# small enough that a partial keeps most of what arrived before a cut.
BLOCK = 64 * 1024

# The two identity windows. Both are re-read off the device, so both are wire
# cost on a resume — 0.01 % of a 4 MB chunk, which is the right price for not
# splicing two cards' files together. The head window covers the `#sdlog` line
# (fmtver, seq, open time) and most of the `#src` block.
HEAD_WINDOW = 256
SEAM_WINDOW = 256

# A chunk name is used as a path component, so it is validated before it becomes
# one: the device supplies it, and `../../x` or `/tmp/x` would otherwise write
# wherever it liked. The writer's own names are `L0000433.LOG`; this is looser
# than that on purpose (a `.UPL` or a renamed card file is still collectable)
# but never a directory, never hidden, never a traversal.
_SAFE_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,63}\Z")

_RETRYABLE_STATUS = frozenset({408, 429})

# A fetch answered with one of these lost a race the next run resolves by itself:
# 404 is a chunk confirmed between index and fetch, 409 the open file named by a
# stale index. Any other 4xx is the device refusing, and that wants a human.
_RACE_STATUS = frozenset({404, 409})

EX_DEFECT = 1
EX_WRONG_TARGET = 3
EX_IOERR = os.EX_IOERR  # 74
EX_TEMPFAIL = os.EX_TEMPFAIL  # 75
EX_NOPERM = os.EX_NOPERM  # 77

# Answers that say "not you". Never retried: behind a Home Assistant relay each
# one is a failed login, and five ban the tunnel (sdlog-fleet-spec C17).
_AUTH_STATUS = frozenset({401, 403})


def _retryable(status: int) -> bool:
    """A status worth asking again about. 5xx on this device usually means the
    httpd lost a race for heap, not that the request was wrong."""
    return status >= 500 or status in _RETRYABLE_STATUS


@dataclass
class Chunk:
    """One entry of ``GET /sdlog/index``. Wire keys: name, seq, bytes, first_t_us,
    last_t_us — ``bytes`` lands in ``size`` because the builtin name would read
    badly everywhere else."""

    name: str
    seq: int
    size: int
    first_t_us: int | None = None
    last_t_us: int | None = None


@dataclass
class Outcome:
    """What one pass over one device did. Reported rather than logged, so the
    caller (and the tests) can assert on it."""

    device: str = ""
    fetched: list[str] = field(default_factory=list)  # bytes came down this run
    resumed: list[str] = field(default_factory=list)  # continued from a partial
    restarted: list[str] = field(default_factory=list)  # a partial was discarded
    confirmed: list[str] = field(default_factory=list)  # the device acknowledged
    skipped: list[str] = field(default_factory=list)  # already archived (dedup)
    failed: list[tuple[str, str]] = field(default_factory=list)  # (name, reason)
    torn: list[tuple[str, str]] = field(
        default_factory=list
    )  # accepted as torn (C12): (name, reason)
    # The subset of ``failed`` lost to the network alone (or to a race the next
    # run resolves). Everything else in ``failed`` is a defect.
    transient: list[str] = field(default_factory=list)
    # The local archive refused a write; the pass stopped there.
    archive_error: str | None = None
    # A 401/403 stopped the pass (C17).
    refused: str | None = None
    # Written into the archive this run — a restarted partial counts what it
    # wrote before it was discarded, because that is what the run cost.
    bytes_fetched: int = 0
    bytes_wire: int = 0  # everything read off the socket, incl. identity windows

    @property
    def defects(self) -> int:
        return len(self.failed) - len(self.transient)


class _Unreachable(Exception):
    """No usable index. ``offline`` says which kind: nothing answered at all (the
    car is not on the WiFi), or something answered that is not the device asked
    for (a wrong port, a DHCP lease now held by another host). The first is
    waited out in silence, the second is a config error."""

    def __init__(self, reason: str, *, offline: bool) -> None:
        super().__init__(reason)
        self.offline = offline


class _ChunkFailed(Exception):
    """This chunk was not collected. The run continues with the next one.
    ``transient`` when only the network (or a self-resolving race) is to blame."""

    def __init__(self, reason: str, *, transient: bool = False) -> None:
        super().__init__(reason)
        self.transient = transient


class _Refused(Exception):
    """401/403. Deliberately not an ``OSError`` (``HTTPError`` is one), so no
    transport handler on the way up can mistake it for a stumble and retry."""


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    """With a token, a 3xx is an answer: urllib would copy ``Authorization``
    to wherever the redirect points (C18)."""

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


class _PinnedHTTP(urllib.request.HTTPHandler):
    """Connect to a cached address while urllib retains the original URL."""

    def __init__(self, url, resolver, *, expect, token):
        super().__init__()
        self.authority = url.netloc.rsplit("@", 1)[-1]
        self.hostname = url.hostname
        self.port = 80 if url.port is None else url.port
        self.resolver = resolver
        self.index_path = url.path + "/sdlog/index"
        self.expect = expect
        self.token = token
        self.address = None
        self.verified_address = None

    def connection(self, _host, *, timeout):
        if self.address is None:
            try:
                addresses = self.resolver(
                    self.hostname, self.port, socket.AF_INET, socket.SOCK_STREAM
                )
            except OSError:
                addresses = []
            if not addresses:
                addresses = self.resolver(
                    self.hostname, self.port, socket.AF_UNSPEC, socket.SOCK_STREAM
                )
            if not addresses:
                raise socket.gaierror(socket.EAI_NONAME, "Name or service not known")
            family, _, _, _, sockaddr = addresses[0]
            address = sockaddr[0]
            if family == socket.AF_INET6:
                if sockaddr[3] and "%" not in address:
                    address += f"%{sockaddr[3]}"
                address = f"[{address}]"
            if self.verified_address is not None and address != self.verified_address:
                self._verify_address(address, timeout)
                self.verified_address = address
            self.address = address
        return http.client.HTTPConnection(
            f"{self.address}:{self.port}", timeout=timeout
        )

    def identity_problem(self, named):
        expected_node = self.hostname.removesuffix(".local")
        if not isinstance(named, str) or named.lower() != expected_node:
            return f"index: the device here calls itself {named!r}, expected {expected_node!r}"
        if self.expect is not None and named != self.expect:
            return f"index: the device here calls itself {named!r}, expected {self.expect!r}"
        return None

    def _verify_address(self, address, timeout):
        conn = http.client.HTTPConnection(f"{address}:{self.port}", timeout=timeout)
        headers = {"Host": self.authority}
        if self.token:
            headers["Authorization"] = f"Bearer {self.token}"
        try:
            conn.request("GET", self.index_path, headers=headers)
            with conn.getresponse() as response:
                if response.status != 200:
                    raise ConnectionError(
                        f"index: HTTP {response.status} {response.reason}"
                    )
                payload = json.load(response)
            named = payload.get("device") if isinstance(payload, dict) else None
            if problem := self.identity_problem(named):
                raise ConnectionError(problem)
        except (OSError, http.client.HTTPException, ValueError) as err:
            raise ConnectionError(f"could not verify address {address}: {err}") from err
        finally:
            conn.close()

    def matches_origin(self, url):
        url = urlparse(url)
        port = 80 if url.port is None else url.port
        return (url.scheme, url.hostname, port) == ("http", self.hostname, self.port)

    def http_open(self, request):
        if request.has_proxy() or not self.matches_origin(request.full_url):
            return super().http_open(request)
        request.add_unredirected_header("Host", self.authority)
        try:
            return self.do_open(self.connection, request)
        except (OSError, http.client.HTTPException) as err:
            self.address = None
            if isinstance(err, (urllib.error.URLError, http.client.HTTPException)):
                raise
            raise urllib.error.URLError(err) from err


class _ArchiveError(Exception):
    """The local disk refused a write. Not a chunk's problem and not the
    network's: every later chunk would meet the same disk, so the pass stops.
    Kept apart from ``OSError`` on purpose — the socket raises that too, and a
    full disk retried as a WiFi stumble downloads the chunk again to nowhere."""


class _Interrupted(Exception):
    """An incomplete or invalid transfer that can be retried without dropping the partial."""


class _Mismatch(Exception):
    """The bytes on disk are not the bytes the device is offering under that
    name. The local copy is not a prefix of this chunk, so continuing it would
    splice two files; the partial is dropped and the chunk fetched whole."""


@dataclass
class _Transfer:
    """The bookkeeping :meth:`Collector.fetch` cannot return through a ``Path``.
    Passed in rather than returned so the byte counts survive a failure."""

    stored: int = 0  # bytes written into the .part
    wire: int = 0  # bytes read off the socket, including discarded attempts
    resumed: bool = False
    restarted: bool = False
    torn: str | None = None  # why the chunk was accepted as torn (C12)


def _size(path: Path) -> int:
    try:
        return path.stat().st_size
    except OSError:
        return 0


def _unlink(path: Path) -> None:
    """Dropping bytes that were already judged useless must not be able to end
    the run — this is called from failure paths only."""
    with suppress(OSError):
        path.unlink(missing_ok=True)


def _read_head(path: Path, count: int) -> bytes:
    if count <= 0:
        return b""
    with path.open("rb") as handle:
        return handle.read(count)


def _read_at(path: Path, offset: int, count: int) -> bytes:
    if count <= 0:
        return b""
    with path.open("rb") as handle:
        handle.seek(offset)
        return handle.read(count)


def _why(err: BaseException) -> str:
    return f"{type(err).__name__}: {err}"


def _seq_of(name: str) -> int:
    """The 7 digits in ``L0000431.LOG``. Only a fallback — the index carries the
    seq — but a chunk with no usable seq would break the oldest-first ordering
    that retention makes matter (§7)."""
    digits = "".join(ch for ch in Path(name).stem if ch.isdigit())
    return int(digits) if digits else 0


def _int_or(value, fallback: int) -> int:
    """A wire field that is absent, null or not a number falls back. ``.get(k, d)``
    covers only the absent case, and JSON ``null`` is the shape a C++ httpd emits
    when it has nothing to say."""
    if value is None:
        return fallback
    try:
        return int(value)
    except (TypeError, ValueError):
        return fallback


def _opt_int(value) -> int | None:
    if value is None:
        return None
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


def safe_name(name: str) -> str:
    """The device names the file; this decides whether that name may become a
    path. Traversal is the whole risk: ``../../x.LOG`` and ``/tmp/x.LOG`` are
    both perfectly good JSON strings."""
    if (
        not isinstance(name, str)
        or Path(name).name != name
        or not _SAFE_NAME.fullmatch(name)
    ):
        raise ValueError(f"unusable chunk name {name!r}")
    return name


def _read_report(path: Path):
    """``(report, problem)`` — the parse and the verdict from one pass, so an
    identity check can look at the header without parsing the file twice."""
    try:
        report = sdlog.parse_file(path)
    except OSError as err:
        return None, f"cannot read: {err}"
    if report.bad_lines:
        number, detail = report.bad_lines[0]
        more = (
            f" (+{len(report.bad_lines) - 1} more)" if len(report.bad_lines) > 1 else ""
        )
        return report, f"malformed line {number}: {detail}{more}"
    if report.legacy:
        return report, "not an sd_logger chunk (M1-era .CSV legend, no #sdlog header)"
    if report.unsupported_version:
        # The bytes may be perfect; this side is simply too old to say. Refusing
        # keeps the chunk on the device for a newer collector, which is the only
        # outcome that does not lose it — confirming it would let retention delete
        # a file nothing has ever read.
        return report, (
            f"write format v{report.format_version}, which this collector cannot verify"
            f" (it reads {', '.join(f'v{v:d}' for v in sdlog.SUPPORTED_FORMAT_VERSIONS)})"
        )
    if report.format_version is None:
        return report, "no #sdlog header — this is not an sd_logger chunk"
    if report.close_reason is None:
        return (
            report,
            "short transfer: no #close line (a sealed chunk always carries one)",
        )
    return report, None


def verify_chunk(path: Path) -> str | None:
    """Decide whether a locally stored chunk is a complete, intact sealed chunk.

    Returns ``None`` if it is, else a short reason. Built on ``sdlog.parse_file``:
    a malformed line is a defect, and a *missing* ``#close`` means the transfer is
    short — a SEALED chunk always carries one, so its absence here is the signal
    that the bytes are incomplete rather than that the device lost power.

    On its own a missing ``#close`` cannot tell short bytes from a file torn on the
    card. :meth:`Collector._fetch` decides that: fewer bytes than the index promised
    is short (transient), exactly the promised bytes twice over is torn (C11–C13).
    """
    return _read_report(path)[1]


def _is_torn(report) -> bool:
    """Parses as an sd_logger chunk, and the only thing missing is `#close`: the
    power-cut signature (a torn last line is already discarded by the reader)."""
    return (
        report is not None
        and not report.bad_lines
        and not report.legacy
        and not report.unsupported_version
        and report.format_version is not None
        and report.close_reason is None
    )


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def _read_json(path: Path) -> dict | None:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    return value if isinstance(value, dict) else None


class Collector:
    """One device, one archive directory, one pass per :meth:`collect` call.

    If supplied, ``on_slice`` receives the byte length of each completed Range
    slice, including any seam bytes and the final short slice.
    """

    def __init__(
        self,
        base_url: str,
        dest: Path | str,
        *,
        device: str | None = None,
        expect: str | None = None,
        timeout: float = DEFAULT_TIMEOUT,
        retries: int = DEFAULT_RETRIES,
        backoff: float = DEFAULT_BACKOFF,
        sleeper: Callable[[float], None] = time.sleep,
        token: str | None = None,
        slice_bytes: int | None = None,
        slice_seconds: float = DEFAULT_SLICE_SECONDS,
        clock: Callable[[], float] = time.monotonic,
        on_slice: Callable[[int], None] | None = None,
        resolver: Callable | None = None,
        pin: bool = True,
    ) -> None:
        if slice_bytes is not None and slice_bytes < 0:
            raise ValueError("slice_bytes must be non-negative")
        if not math.isfinite(slice_seconds) or slice_seconds <= 0:
            raise ValueError("slice_seconds must be finite and positive")
        self.slice_bytes = slice_bytes
        self.slice_seconds = slice_seconds
        self.clock = clock
        self.on_slice = on_slice
        self.base_url = base_url.rstrip("/")
        self._token = token
        url = urlparse(self.base_url)
        self._pin = None
        handlers = [_NoRedirect] if token else []
        self._proxied = bool(
            urllib.request.getproxies().get(url.scheme)
            and not urllib.request.proxy_bypass(url.netloc)
        )
        if (
            pin
            and url.scheme == "http"
            and url.hostname
            and url.hostname.endswith(".local")
            and not self._proxied
        ):
            self._pin = _PinnedHTTP(
                url,
                socket.getaddrinfo if resolver is None else resolver,
                expect=expect,
                token=token,
            )
            handlers.append(self._pin)
        self._opener = urllib.request.build_opener(*handlers)
        self.dest = Path(dest)
        # An explicit name wins; otherwise the index says who it is; otherwise the
        # host out of the URL. The name is half the dedup key, so it has to be
        # stable across runs — which is why guessing it is the last resort.
        self.device = device or ""
        self._device_pinned = bool(device)
        # The name the device must give in its index, or nothing is collected.
        # An unattended caller pins each URL to a device this way, so a lease
        # that moved to another host cannot credit the wrong device's heartbeat.
        self.expect = expect
        self.timeout = timeout
        self.retries = retries
        self.backoff = backoff
        self.sleeper = sleeper
        # Set by collect(): the device never answered, as opposed to answering
        # and refusing; ``offline`` narrows it to "nothing answered at all".
        self.unreachable = False
        self.offline = False
        # Entries the index offered that could not be understood. Kept rather
        # than raised: one broken entry costs one chunk, not the run.
        self.index_problems: list[tuple[str, str]] = []

    # ------------------------------------------------------------------ plumbing

    def _attempts(self) -> Iterator[int]:
        """Attempt numbers, sleeping between them and never after the last.

        ``retries`` is attempts per chunk per run — not retries *after* the first
        — so ``retries=1`` means one try and no sleep, which is what makes a
        cross-run resume observable instead of hidden by an in-run retry.
        """
        total = max(1, int(self.retries))
        for number in range(total):
            if number:
                self.sleeper(self.backoff * (2 ** (number - 1)))
            yield number

    def _open(
        self,
        path: str,
        *,
        method: str = "GET",
        headers: dict | None = None,
        data=None,
        timeout: float | None = None,
    ):
        headers = dict(headers or {})
        if self._token:
            headers["Authorization"] = f"Bearer {self._token}"
        request = urllib.request.Request(
            self.base_url + path, data=data, headers=headers, method=method
        )
        try:
            return self._opener.open(
                request, timeout=self.timeout if timeout is None else timeout
            )
        except urllib.error.HTTPError as err:
            if err.code not in _AUTH_STATUS:
                raise
            err.close()
            raise _Refused(f"{method} {path}: HTTP {err.code} {err.reason}") from None

    def _drop_pin(self):
        if self._pin is not None:
            self._pin.address = None

    def _read_body(self, response, *args):
        try:
            return response.read(*args)
        except (OSError, http.client.HTTPException):
            self._drop_pin()
            raise

    def _short_body(self, message):
        self._drop_pin()
        return _Interrupted(message)

    def _transport_reason(self, err: BaseException) -> str:
        # The opener and slice connection handle failures before headers.
        # Protocol exceptions while reading a body also discard the pin.
        if isinstance(err, http.client.HTTPException):
            self._drop_pin()
        return _why(err)

    def _name(self) -> str:
        return self.device or urlparse(self.base_url).hostname or "device"

    # -------------------------------------------------------------------- routes

    def index(self) -> list[Chunk]:
        """``GET /sdlog/index``, oldest seq first.

        The device lists in whatever order it walked the directory. Ordering is
        the collector's job because retention drops the *oldest* un-collected
        chunk when the card fills (§7), so the oldest is the one racing deletion.

        Raises :class:`_Unreachable` only when the device gave no usable answer at
        all. A single unusable *entry* never raises — see ``index_problems``.
        """
        self.index_problems = []
        payload = None
        reason = "no attempt was made"
        for _ in self._attempts():
            try:
                with self._open("/sdlog/index") as response:
                    body = self._read_body(response)
                    answer_url = response.geturl() if self._pin is not None else None
            except urllib.error.HTTPError as err:
                reason = f"HTTP {err.code} {err.reason}"
                if _retryable(err.code):
                    # A busy httpd, not a wrong request (§5a: ~10 KB of heap).
                    continue
                # Any other status is an answer; asking again will not change it.
                raise _Unreachable(f"index: {reason}", offline=False) from err
            except (OSError, http.client.HTTPException) as err:
                reason = self._transport_reason(err)
                continue
            # A whole reply arrived. Whatever it is, asking again will not change
            # its shape, so say what arrived instead of leaving the operator with
            # the last transport error (or with none at all).
            try:
                payload = json.loads(body.decode("utf-8"))
            except ValueError as err:
                raise _Unreachable(
                    f"index: the reply is not JSON ({err})", offline=False
                ) from err
            if not isinstance(payload, dict):
                raise _Unreachable(
                    f"index: the index is not a JSON object but a {type(payload).__name__}",
                    offline=False,
                )
            break
        if not isinstance(payload, dict):
            raise _Unreachable(f"index: {reason}", offline=True)

        named = payload.get("device")
        if self._pin is not None:
            if problem := self._pin.identity_problem(named):
                raise _Unreachable(problem, offline=False)
            if self._pin.matches_origin(answer_url):
                self._pin.verified_address = self._pin.address
        elif self.expect is not None and named != self.expect:
            raise _Unreachable(
                f"index: the device here calls itself {named!r}, expected {self.expect!r}",
                offline=False,
            )
        if named and not self._device_pinned:
            self.device = str(named)

        entries = payload.get("chunks")
        if not isinstance(entries, list):
            entries = []
        chunks = []
        seen = set()
        for entry in entries:
            try:
                chunk = _chunk_of(entry)
            except ValueError as err:
                self.index_problems.append((_entry_label(entry), str(err)))
                continue
            # A name listed twice is one chunk listed twice. Collecting it twice
            # would confirm it, then meet the 404 its own confirm just created.
            if chunk.name in seen:
                continue
            seen.add(chunk.name)
            chunks.append(chunk)
        chunks.sort(key=lambda chunk: (chunk.seq, chunk.name))
        return chunks

    def archive_dir(self) -> Path:
        return self.dest / self._name()

    def archive_path(self, name: str) -> Path:
        return self.archive_dir() / safe_name(name)

    def partial_path(self, name: str) -> Path:
        return self.archive_dir() / (safe_name(name) + PART_SUFFIX)

    def candidate_path(self, name: str) -> Path:
        return self.archive_dir() / (safe_name(name) + CANDIDATE_SUFFIX)

    def torn_path(self, name: str) -> Path:
        return self.archive_dir() / (safe_name(name) + TORN_SUFFIX)

    def fetch(self, chunk: Chunk) -> Path:
        """Bytes to disk, resuming a partial with ``Range``. No confirm here."""
        return self._fetch(chunk, _Transfer())

    # ------------------------------------------------------------------ identity

    def _probe_head(self, chunk: Chunk, count: int, transfer: _Transfer) -> bytes:
        """The chunk's first ``count`` bytes, off the device, now.

        Only the window is read and then the response is dropped: a device that
        ignores the end of the range and starts sending 4 MB costs one closed
        socket, not the chunk.

        A window that arrives short is a cut connection, not a verdict —
        :class:`_Interrupted`, so the caller retries instead of concluding
        anything about bytes it never saw. Getting that backwards would let a
        WiFi drop delete a good partial.
        """
        headers = {"Range": f"bytes=0-{count - 1}"}
        data = b""
        with self._open(f"/sdlog/f/{quote(chunk.name)}", headers=headers) as response:
            promised = response.headers.get("Content-Length")
            promised = int(promised) if promised is not None else None
            while len(data) < count:
                block = self._read_body(response, count - len(data))
                if not block:
                    break
                data += block
        transfer.wire += len(data)
        # A device that ignored the end of the range promises far more than the
        # window; only what was asked for counts as owed.
        owed = count if promised is None else min(promised, count)
        if len(data) < owed:
            raise self._short_body(
                f"identity window ended after {len(data)} of {owed} bytes"
            )
        return data

    def _prove_local(self, chunk: Chunk, path: Path, transfer: _Transfer) -> None:
        """Are the bytes at ``path`` the first bytes of the chunk being offered?

        ``seq`` restarts at 0 on a fresh card and `sd_logger.cpp` rescans it on
        every remount ("the card may be a different one"), so a name is not an
        identity and neither is a length. Raises :class:`_Mismatch` if not.
        """
        local = _size(path)
        if local <= 0:
            raise _Mismatch("the local copy is empty")
        if chunk.size and local > chunk.size:
            raise _Mismatch(
                f"local copy holds {local} B, the device offers {chunk.size} B"
            )
        want = min(local, HEAD_WINDOW)
        head = self._probe_head(chunk, want, transfer)
        if len(head) < want:
            # The device's whole file is shorter than the head of what is held
            # locally, so the local bytes cannot be a prefix of it.
            raise _Mismatch(f"the device holds only {len(head)} B under this name")
        if head != _read_head(path, len(head)):
            raise _Mismatch(
                "the local copy's first bytes are not this chunk's first bytes"
            )

    def _already_have(self, chunk: Chunk, transfer: _Transfer) -> None:
        """``None`` when the archived file under this name really is this chunk.

        This is the gate in front of the dedup skip, and the skip ends in a
        confirm — which is a licence to delete. Confirming on the strength of a
        filename is how a chunk that was never collected becomes deletable, so
        the archived copy has to answer for itself: right length, still parses,
        right seq inside, and the same head the device is serving right now.

        Raises :class:`_ChunkFailed` otherwise: a disagreement is a defect (two
        files under one name — a human decides which to keep), a re-check the
        network ate is transient.
        """

        def defect(problem: str) -> _ChunkFailed:
            return _ChunkFailed(f"{problem} — nothing was confirmed")

        path = self.archive_path(chunk.name)
        local = _size(path)
        if chunk.size and local != chunk.size:
            raise defect(
                f"archived copy is {local} B, the device offers {chunk.size} B"
            )
        report, problem = _read_report(path)
        if problem is not None and _is_torn(report):
            # Accepted as torn on an earlier run (C12) whose confirm did not stick:
            # the sidecar vouches for exactly these bytes.
            sidecar = _read_json(self.torn_path(chunk.name)) or {}
            if sidecar.get("sha256") == _sha256(path):
                problem = None
        if problem is not None:
            raise defect(f"archived copy does not verify ({problem})")
        if chunk.seq and report.seq is not None and report.seq != chunk.seq:
            raise defect(
                f"archived copy carries seq {report.seq}, the index says {chunk.seq}"
            )
        reason = "no attempt was made"
        for _ in self._attempts():
            try:
                self._prove_local(chunk, path, transfer)
            except _Mismatch as err:
                raise defect(str(err)) from err
            except _Interrupted as err:
                reason = str(err)
                continue
            except urllib.error.HTTPError as err:
                reason = f"HTTP {err.code} {err.reason}"
                if _retryable(err.code):
                    continue
                raise _ChunkFailed(
                    f"could not re-check against the device: {reason} — nothing was confirmed",
                    transient=err.code in _RACE_STATUS,
                ) from err
            except (OSError, http.client.HTTPException) as err:
                reason = self._transport_reason(err)
                continue
            else:
                return
        raise _ChunkFailed(
            f"could not re-check against the device: {reason} — nothing was confirmed",
            transient=True,
        )

    # --------------------------------------------------------------------- fetch

    def _fetch(self, chunk: Chunk, transfer: _Transfer) -> Path:
        directory = self.archive_dir()
        try:
            directory.mkdir(parents=True, exist_ok=True)
        except OSError as err:
            # A full disk or an archive root that is not a directory. Every
            # chunk after this one would meet the same, so the pass stops.
            raise _ArchiveError(f"cannot open the archive directory: {err}") from err
        partial = self.partial_path(chunk.name)
        final = self.archive_path(chunk.name)

        complete = False
        reason = "no attempt was made"
        for _ in self._attempts():
            offset = _size(partial)
            try:
                if offset:
                    # Bytes we did not write in this call are bytes of unknown
                    # provenance, and so are bytes written before a device could
                    # have had its card swapped. Prove them or drop them.
                    self._prove_local(chunk, partial, transfer)
                    if chunk.size and offset == chunk.size:
                        # A previous run got every byte and died before the
                        # rename. They are already here; do not pay again.
                        complete = True
                        break
                self._download(chunk, partial, offset, transfer)
            except _Mismatch as err:
                _unlink(partial)
                transfer.restarted = True
                reason = f"discarded the partial: {err}"
                continue
            except urllib.error.HTTPError as err:
                if err.code == 416:
                    # We asked from beyond the end of what the device holds, so
                    # what we hold is not a prefix of it. (A partial that is
                    # merely complete never gets here — that is the length check
                    # above.)
                    _unlink(partial)
                    transfer.restarted = True
                    reason = (
                        "discarded the partial: it is longer than the chunk offered"
                    )
                    continue
                if 400 <= err.code < 500:
                    # 409 is the open file out of a stale index and 404 is a chunk
                    # already confirmed. Both are answers, not stumbles: this run
                    # is done with the chunk, and the next ones still get theirs.
                    # Those two resolve by themselves; any other 4xx is a refusal.
                    raise _ChunkFailed(
                        f"HTTP {err.code} {err.reason}",
                        transient=err.code in _RACE_STATUS,
                    ) from err
                reason = f"HTTP {err.code} {err.reason}"
            except _Interrupted as err:
                reason = str(err)
            except (OSError, http.client.HTTPException) as err:
                reason = self._transport_reason(err)
            else:
                complete = True
                break

        if not complete:
            # Every attempt ended in the network (or in a partial dropped for a
            # whole refetch the attempts ran out before). The partial, if any,
            # is where the next run resumes.
            raise _ChunkFailed(reason, transient=True)

        problem = verify_chunk(partial)
        report = _read_report(partial)[0] if problem is not None else None
        if problem is not None and _is_torn(report):
            if not chunk.size or _size(partial) != chunk.size:
                # Fewer bytes than the index promised: lost on the way, not torn on
                # the card (C14). The partial stays; the next run resumes it.
                raise _ChunkFailed(
                    f"short transfer: {_size(partial)} of {chunk.size or '?'} B and no #close",
                    transient=True,
                )
            transfer.torn = self._torn_sighting(chunk, partial, report)
            problem = None
        if problem is not None:
            # Every promised byte arrived and the result still does not parse, so
            # a retry would fetch the same bytes. Drop them: a bad partial left in
            # place would be resumed *past* on the next run and never heal.
            _unlink(partial)
            raise _ChunkFailed(problem)
        # Only now does the chunk get its final name. Anything without `.part` is
        # complete and verified — that is the whole on-disk state machine.
        if final.exists():
            # The archive is append-only: a file that appeared under this name
            # while we fetched (a second collector without the fleet's lock) is
            # never replaced. The bytes stay in the partial for a human.
            raise _ChunkFailed(
                f"{final.name} appeared in the archive meanwhile — not replaced"
            )
        try:
            if transfer.torn is not None:
                # Sidecar first: an archived torn file without it would read as a
                # defect to the decoder and to the dedup check.
                self._write_torn_sidecar(chunk, partial, transfer.torn)
            partial.replace(final)
        except OSError as err:
            raise _ArchiveError(f"cannot store as {final.name}: {err}") from err
        if transfer.torn is not None:
            self._drop_candidate(chunk.name)
        return final

    # ------------------------------------------------------------------- torn

    def _drop_candidate(self, name: str) -> None:
        _unlink(self.candidate_path(name))
        _unlink(
            self.candidate_path(name).with_name(
                self.candidate_path(name).name + ".json"
            )
        )

    def _torn_sighting(self, chunk: Chunk, partial: Path, report) -> str:
        """A full fetch without `#close` (C11–C13). Returns the reason when this
        sighting equals the previous one; otherwise keeps the bytes as a candidate
        and raises — transient while sightings remain, a defect after that."""
        named = [ident.get("id") for ident in report.idents if ident.get("id")]
        origin = report.origin or (named[0] if named else None)
        if chunk.seq and report.seq is not None and report.seq != chunk.seq:
            problem = f"torn chunk carries seq {report.seq}, the index says {chunk.seq}"
        elif self.expect is not None and origin is not None and origin != self.expect:
            problem = f"torn chunk names device {origin!r}, expected {self.expect!r}"
        else:
            problem = None
        if problem is not None:
            _unlink(partial)
            self._drop_candidate(chunk.name)
            raise _ChunkFailed(problem)
        size, sha = _size(partial), _sha256(partial)
        candidate = self.candidate_path(chunk.name)
        meta_path = candidate.with_name(candidate.name + ".json")
        before = _read_json(meta_path)
        if (
            before
            and before.get("bytes") == size
            and before.get("sha256") == sha
            and candidate.is_file()
        ):
            return f"torn on the card: no #close, {size} B stable over two full fetches"
        seen = int(before.get("seen", 0)) + 1 if before else 1
        if seen >= TORN_MAX_SIGHTINGS:
            _unlink(partial)
            self._drop_candidate(chunk.name)
            raise _ChunkFailed(
                f"no #close and not stable: {seen} full fetches, no two equal in a row"
            )
        try:
            partial.replace(candidate)
            meta_path.write_text(
                json.dumps({"bytes": size, "sha256": sha, "seen": seen}) + "\n",
                encoding="utf-8",
            )
        except OSError as err:
            raise _ArchiveError(f"cannot keep {candidate.name}: {err}") from err
        raise _ChunkFailed(
            f"no #close: torn candidate ({size} B, sighting {seen}), taken when the next full fetch is equal",
            transient=True,
        )

    def _write_torn_sidecar(self, chunk: Chunk, partial: Path, reason: str) -> None:
        sidecar = {
            "device": self._name(),
            "name": chunk.name,
            "bytes": _size(partial),
            "sha256": _sha256(partial),
            "reason": reason,
            "accepted_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        }
        self.torn_path(chunk.name).write_text(
            json.dumps(sidecar, indent=2) + "\n", encoding="utf-8"
        )

    def _download(
        self, chunk: Chunk, partial: Path, offset: int, transfer: _Transfer
    ) -> None:
        """One attempt. Appends to ``partial`` and raises if the body ran short.

        A resume asks from ``offset - SEAM_WINDOW`` and compares that window with
        what is already on disk before appending a byte. Without it, a resume is
        a byte offset into a file nobody checked was the same file: the result
        splices two chunks, lands on exactly the promised length, and parses
        clean, so no later check can catch it.
        """
        overlap = min(offset, SEAM_WINDOW)
        start = offset - overlap
        headers = {}
        if offset:
            headers["Range"] = f"bytes={start}-"
        path = f"/sdlog/f/{quote(chunk.name)}"
        if self.slice_bytes != 0 and chunk.size > 0 and not self._proxied:
            self._download_slices(chunk, partial, path, start, offset, transfer)
            return
        with self._open(path, headers=headers) as response:
            if offset and response.status != 206:
                # A full response replaces the partial once bytes arrive.
                self._write_body(response, partial, 0, 0, transfer, mode="wb")
            else:
                transfer.resumed |= bool(offset)
                self._write_body(response, partial, start, overlap, transfer)

    def _download_slices(
        self,
        chunk: Chunk,
        partial: Path,
        path: str,
        start: int,
        offset: int,
        transfer: _Transfer,
    ) -> None:
        """Fetch bounded ranges, comparing only the overlap of a real resume."""
        url = urlparse(self.base_url)
        connection_type = (
            http.client.HTTPSConnection
            if url.scheme == "https"
            else http.client.HTTPConnection
        )
        target = url.path + path
        headers = {"Authorization": f"Bearer {self._token}"} if self._token else {}
        if self._pin is None:
            conn = connection_type(url.hostname, url.port, timeout=self.timeout)
        else:
            conn = self._pin.connection(url.hostname, timeout=self.timeout)
            headers["Host"] = self._pin.authority
        adaptive = self.slice_bytes is None
        size = self.slice_bytes or INITIAL_SLICE_BYTES
        rate = None
        try:
            while start < chunk.size:
                end = min(start + size, chunk.size) - 1
                length = end - start + 1
                headers["Range"] = f"bytes={start}-{end}"
                sent_at = self.clock() if adaptive else None
                try:
                    conn.request("GET", target, headers=headers)
                    response = conn.getresponse()
                except OSError:
                    self._drop_pin()
                    raise
                with response:
                    status = response.status
                    if status in _AUTH_STATUS:
                        raise _Refused(f"GET {path}: HTTP {status} {response.reason}")
                    if status == 200:
                        # The server ignored Range. Consume the full file as a
                        # replacement, even if it honored earlier slices.
                        if start or offset:
                            transfer.restarted = True
                        self._write_body(
                            response,
                            partial,
                            0,
                            0,
                            transfer,
                            mode="wb",
                            length=chunk.size,
                        )
                        return
                    if status != 206:
                        raise urllib.error.HTTPError(
                            self.base_url + path,
                            status,
                            response.reason,
                            response.headers,
                            None,
                        )
                    received_range = response.headers.get("Content-Range")
                    if received_range != f"bytes {start}-{end}/{chunk.size}":
                        raise _Interrupted(
                            f"unexpected Content-Range {received_range!r} for {headers['Range']}"
                        )
                    overlap = max(0, min(offset, end + 1) - start)
                    received_at = self._write_body(
                        response,
                        partial,
                        start,
                        overlap,
                        transfer,
                        length=length,
                        timed=adaptive,
                    )
                    transfer.resumed |= bool(overlap)
                if self.on_slice is not None:
                    self.on_slice(length)
                if (
                    sent_at is not None
                    and received_at is not None
                    and received_at > sent_at
                ):
                    sample = length / (received_at - sent_at)
                    rate = sample if rate is None else 0.5 * rate + 0.5 * sample
                    size = int(
                        min(
                            MAX_SLICE_BYTES,
                            max(MIN_SLICE_BYTES, rate * self.slice_seconds),
                        )
                    )
                start = end + 1
        finally:
            conn.close()

    def _write_body(
        self,
        response,
        partial: Path,
        start: int,
        overlap: int,
        transfer: _Transfer,
        *,
        mode: str = "ab",
        length: int | None = None,
        timed: bool = False,
    ) -> float | None:
        promised = response.headers.get("Content-Length")
        if length is None:
            promised = int(promised) if promised is not None else None
        else:
            if promised is not None and promised != str(length):
                raise _Interrupted(
                    f"unexpected Content-Length: {promised}, expected {length}"
                )
            promised = length
        expect = _read_at(partial, start, overlap)
        # Opened lazily so a response that carries no body — a refusal, a cut
        # before the first byte — never leaves an empty `.part` in the archive
        # and never truncates one that is already there.
        handle = None
        received_at = None
        got = 0
        seen = b""
        try:
            while True:
                block = self._read_body(response, BLOCK)
                if not block:
                    break
                transfer.wire += len(block)
                got += len(block)
                if timed and got == length:
                    received_at = self.clock()
                if length is not None and got > length:
                    raise _Interrupted(f"body exceeded the requested {length} bytes")
                if len(seen) < overlap:
                    want = overlap - len(seen)
                    seen += block[:want]
                    block = block[want:]
                    if len(seen) == overlap and seen != expect:
                        raise _Mismatch(
                            "the bytes under the resume point are not the ones held locally"
                        )
                if not block:
                    continue
                # The disk's errors are not the socket's. Both are OSError,
                # and the attempt loop retries OSError as a WiFi stumble.
                try:
                    if handle is None:
                        handle = partial.open(mode)
                    handle.write(block)
                except OSError as err:
                    raise _ArchiveError(f"cannot write {partial.name}: {err}") from err
                transfer.stored += len(block)
        finally:
            if handle is not None:
                try:
                    handle.close()
                except OSError as err:
                    # A buffered write that only fails at the flush.
                    raise _ArchiveError(f"cannot write {partial.name}: {err}") from err
        if overlap and len(seen) < overlap:
            # Cut inside the overlap window: nothing was appended and nothing was
            # proved, which is a failed attempt like any other short body.
            raise self._short_body(
                f"body ended after {got} bytes, inside the resume window"
            )
        if promised is not None and got < promised:
            # No status code says this happened. The car drove out of range.
            raise self._short_body(
                f"body ended after {start + got} of {start + promised} bytes"
            )

        return received_at

    def confirm(self, name: str) -> bool:
        """``POST /sdlog/done/<name>``. Idempotent; only ever called on a chunk
        already archived, verified and re-proved against the device."""
        return self._confirm(name) is None

    def _confirm(self, name: str) -> _ChunkFailed | None:
        """``None`` once the device acknowledged, else why not. A confirm the
        network ate is transient (the dedup path resends it next run); a refusal
        is the device telling us something, and is a defect."""
        reason = "no attempt was made"
        for _ in self._attempts():
            try:
                with self._open(
                    f"/sdlog/done/{quote(name)}", method="POST", data=b""
                ) as response:
                    if response.status == 200:
                        return None
                    if _retryable(response.status):
                        reason = f"HTTP {response.status}"
                        continue
                    return _ChunkFailed(f"confirm: HTTP {response.status}")
            except urllib.error.HTTPError as err:
                reason = f"HTTP {err.code} {err.reason}"
                if _retryable(err.code):
                    continue
                # The device answered and refused. Treating that as sent is the
                # mistake that deletes a chunk nobody ever acknowledged, so the
                # chunk simply comes back next run.
                return _ChunkFailed(f"confirm: {reason}")
            except (OSError, http.client.HTTPException) as err:
                reason = self._transport_reason(err)
                continue
        return _ChunkFailed(f"confirm: {reason}", transient=True)

    # ----------------------------------------------------------------- the pass

    def collect(self) -> Outcome:
        """One pass: index, then fetch/verify/confirm each chunk oldest first.

        Never raises — not on a network fault, not on an index entry that makes
        no sense. A car that drove away mid-run is the expected case, and every
        partial is left exactly where the next run wants to find it.
        """
        outcome = Outcome()
        if self._pin is not None:
            self._pin.address = None
            self._pin.verified_address = None
        self.unreachable = False
        self.offline = False
        try:
            self._collect(outcome)
        except _Refused as err:
            # Not one more request this pass, whatever was in flight (C17).
            outcome.device = outcome.device or self._name()
            outcome.refused = str(err)
            outcome.failed.append(("<refused>", str(err)))
        return outcome

    def _collect(self, outcome: Outcome) -> None:
        try:
            chunks = self.index()
        except _Unreachable as err:
            self.unreachable = True
            self.offline = err.offline
            outcome.device = self._name()
            outcome.failed.append(("<index>", str(err)))
            return
        outcome.device = self._name()
        outcome.failed.extend(self.index_problems)

        for chunk in chunks:
            transfer = _Transfer()
            try:
                if self.archive_path(chunk.name).is_file():
                    # Dedup on (device, seq): the archive already holds a file of
                    # this name, so the device is probably re-serving one whose
                    # confirm did not stick. Skip the bytes — the point of the key
                    # is not paying for them twice — but only once the copy on
                    # disk has answered for being this chunk, because what follows
                    # is a confirm.
                    self._already_have(chunk, transfer)
                    outcome.skipped.append(chunk.name)
                else:
                    self._fetch(chunk, transfer)
                    outcome.fetched.append(chunk.name)
                    if transfer.torn is not None:
                        outcome.torn.append((chunk.name, transfer.torn))
                    if transfer.resumed:
                        outcome.resumed.append(chunk.name)
                    if transfer.restarted:
                        outcome.restarted.append(chunk.name)
            except _ChunkFailed as err:
                _record_failure(outcome, chunk.name, err)
                continue
            except _ArchiveError as err:
                outcome.archive_error = str(err)
                outcome.failed.append((chunk.name, str(err)))
                break
            finally:
                outcome.bytes_fetched += transfer.stored
                outcome.bytes_wire += transfer.wire

            problem = self._confirm(chunk.name)
            if problem is None:
                outcome.confirmed.append(chunk.name)
            else:
                _record_failure(outcome, chunk.name, problem)


def _record_failure(outcome: Outcome, name: str, err: _ChunkFailed) -> None:
    outcome.failed.append((name, str(err)))
    if err.transient:
        outcome.transient.append(name)


def exit_status(pull: Collector, outcome: Outcome) -> int:
    """The pass as one code, most severe first (sdlog-fleet-spec §2)."""
    if outcome.refused is not None:
        return EX_NOPERM
    if outcome.archive_error is not None:
        return EX_IOERR
    if pull.unreachable:
        return EX_TEMPFAIL if pull.offline else EX_WRONG_TARGET
    if outcome.defects:
        return EX_DEFECT
    if outcome.failed:
        return EX_TEMPFAIL
    return 0


def _entry_label(entry) -> str:
    """What to call an index entry that could not be parsed. Its own name if it
    has a printable one, so the operator can find it in the device's listing."""
    if isinstance(entry, dict):
        name = entry.get("name")
        if isinstance(name, str) and name.strip():
            return name[:40]
    return "<index entry>"


def _chunk_of(entry) -> Chunk:
    """One wire entry to a :class:`Chunk`, or ``ValueError`` with the reason.

    Tolerant where tolerance is safe (a null or absent ``seq`` falls back to the
    digits in the name), strict where it is not (the name becomes a path).
    """
    if not isinstance(entry, dict):
        raise ValueError(f"index entry is not an object: {type(entry).__name__}")
    name = entry.get("name")
    if not isinstance(name, str) or not name:
        raise ValueError("index entry has no usable 'name'")
    safe_name(name)
    return Chunk(
        name=name,
        seq=_int_or(entry.get("seq"), _seq_of(name)),
        size=_int_or(entry.get("bytes"), 0),
        first_t_us=_opt_int(entry.get("first_t_us")),
        last_t_us=_opt_int(entry.get("last_t_us")),
    )


def _human(count: int) -> str:
    if count < 1024:
        return f"{count} B"
    if count < 1024 * 1024:
        return f"{count / 1024:.1f} KB"
    return f"{count / (1024 * 1024):.1f} MB"


def print_outcome(outcome: Outcome) -> None:
    parts = [f"{len(outcome.fetched)} fetched ({_human(outcome.bytes_fetched)})"]
    if outcome.resumed:
        parts.append(f"{len(outcome.resumed)} resumed")
    if outcome.restarted:
        parts.append(f"{len(outcome.restarted)} restarted")
    if outcome.skipped:
        parts.append(f"{len(outcome.skipped)} already had")
    parts.append(f"{len(outcome.confirmed)} confirmed")
    if outcome.bytes_wire != outcome.bytes_fetched:
        # Identity windows, and the attempts that were thrown away. Over car WiFi
        # the difference between what was paid for and what was kept is the
        # number that explains a slow run.
        parts.append(f"{_human(outcome.bytes_wire)} off the wire")
    if outcome.torn:
        parts.append(
            f"{len(outcome.torn)} torn accepted ({', '.join(name for name, _ in outcome.torn)})"
        )
    # TORN lines before the summary: the fleet keeps the last line as the summary.
    for name, reason in outcome.torn:
        print(f"TORN {name}: {reason}")
    print(f"{outcome.device}: " + ", ".join(parts))
    for name, reason in outcome.failed:
        print(f"  LEFT   {name}: {reason}", file=sys.stderr)


def cmd_pull(args) -> int:
    pull = Collector(
        args.url,
        args.into,
        device=args.device,
        expect=args.expect,
        timeout=args.timeout,
        retries=args.retries,
        backoff=args.backoff,
        token=args.token,
        slice_bytes=None if args.slice_kb is None else args.slice_kb * 1024,
        slice_seconds=args.slice_seconds,
        pin=not args.no_pin,
    )
    outcome = pull.collect()
    if outcome.refused is not None:
        print(
            f"{args.url}: REFUSED — {outcome.refused}; not asking again this pass",
            file=sys.stderr,
        )
        return EX_NOPERM
    if pull.unreachable:
        # Not a chunk report: nothing was listed, so counting zeroes would read
        # like a clean run against a parked car with nothing to give.
        why = outcome.failed[0][1] if outcome.failed else "no answer"
        what = "unreachable" if pull.offline else "not the device asked for"
        print(f"{args.url}: {what} — {why}", file=sys.stderr)
        return exit_status(pull, outcome)
    print_outcome(outcome)
    if outcome.archive_error is not None:
        print(
            f"  STOPPED: the archive cannot be written — {outcome.archive_error}",
            file=sys.stderr,
        )
    return exit_status(pull, outcome)


def cmd_index(args) -> int:
    """What the device says it is holding. Read-only: nothing is confirmed, so
    this is the safe thing to point at a car mid-drive."""
    pull = Collector(
        args.url,
        ".",
        timeout=args.timeout,
        retries=args.retries,
        backoff=0.5,
        token=args.token,
    )
    try:
        chunks = pull.index()
    except _Refused as err:
        print(f"{args.url}: REFUSED — {err}", file=sys.stderr)
        return EX_NOPERM
    except _Unreachable as err:
        print(f"{args.url}: {err}", file=sys.stderr)
        return EX_TEMPFAIL if err.offline else EX_WRONG_TARGET
    total = sum(chunk.size for chunk in chunks)
    print(f"{pull._name()}: {len(chunks)} sealed chunk(s), {_human(total)}")
    for chunk in chunks:
        span = "-"
        if chunk.first_t_us is not None and chunk.last_t_us is not None:
            span = f"{(chunk.last_t_us - chunk.first_t_us) / 1e6:.1f}s"
        print(f"  {chunk.name}  seq={chunk.seq}  {_human(chunk.size):>9}  span={span}")
    for name, why in pull.index_problems:
        print(f"  SKIPPED {name}: {why}", file=sys.stderr)
    return 1 if pull.index_problems else 0


TOKEN_FILE_HELP = "send 'Authorization: Bearer <first line>' (e.g. a Home Assistant sdlog_relay); mode 0600"


def read_token(path: Path) -> str:
    """The bearer token: the file's first line, stripped (C16). Refused like an
    ssh key when group or others can read it."""
    try:
        mode = path.stat().st_mode
        text = path.read_text(encoding="utf-8")
    except OSError as err:
        raise ValueError(f"cannot read {path}: {err.strerror}") from None
    if mode & 0o077:
        raise ValueError(
            f"{path} is readable by group or others (mode {mode & 0o777:o}); chmod 600 it"
        )
    lines = text.splitlines()
    token = lines[0].strip() if lines else ""
    if not token:
        raise ValueError(f"{path} is empty")
    return token


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Pull sealed sd_logger chunks off a device.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    sub = parser.add_subparsers(dest="command", required=True)

    pull = sub.add_parser("pull", help="fetch, verify and confirm every sealed chunk")
    pull.add_argument("url", help="device base url, e.g. http://mr-orange.local:8080")
    pull.add_argument(
        "--into", required=True, help="archive root; chunks land in <into>/<device>/"
    )
    pull.add_argument(
        "--device", help="archive under this name instead of the one the index gives"
    )
    pull.add_argument(
        "--expect",
        metavar="NAME",
        help="collect nothing (exit 3) unless the index names this device",
    )
    pull.add_argument(
        "--retries",
        type=int,
        default=DEFAULT_RETRIES,
        help=f"attempts per chunk per run, not retries after the first (default {DEFAULT_RETRIES})",
    )
    pull.add_argument(
        "--backoff", type=float, default=DEFAULT_BACKOFF, help="seconds, doubling"
    )
    pull.add_argument(
        "--slice-kb",
        type=int,
        help="fixed Range slice size in KiB (0: unsliced, omitted: adaptive)",
    )
    pull.add_argument(
        "--slice-seconds",
        type=float,
        default=DEFAULT_SLICE_SECONDS,
        help=f"target adaptive slice duration in seconds (default: {DEFAULT_SLICE_SECONDS})",
    )
    pull.add_argument(
        "--no-pin", action="store_true", help="use name-based connections for .local"
    )
    pull.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT)
    pull.add_argument("--token-file", metavar="PATH", help=TOKEN_FILE_HELP)
    pull.set_defaults(func=cmd_pull)

    index = sub.add_parser(
        "index", help="list what the device is holding, confirm nothing"
    )
    index.add_argument("url")
    index.add_argument("--retries", type=int, default=DEFAULT_RETRIES)
    index.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT)
    index.add_argument("--token-file", metavar="PATH", help=TOKEN_FILE_HELP)
    index.set_defaults(func=cmd_index)

    args = parser.parse_args(argv)
    if args.command == "pull":
        if args.slice_kb is not None and args.slice_kb < 0:
            parser.error("--slice-kb must be non-negative")
        if not math.isfinite(args.slice_seconds) or args.slice_seconds <= 0:
            parser.error("--slice-seconds must be finite and positive")
    args.token = None
    if args.token_file is not None:
        try:
            args.token = read_token(Path(args.token_file))
        except ValueError as err:
            # argparse's own exit 2: a usage error, and nothing has been sent.
            parser.error(f"--token-file: {err}")
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
