#!/usr/bin/env python3
"""Read back an sd_logger card file (write format v2, docs/sd_logger-spec.md §6).

The card is the only artifact that survives a run, and a bench operator's two
questions about one are "is it intact?" and "did anything get dropped?". Both are
answerable from the file itself and neither is answerable by eye once a file runs
to 32 MB, which is what this exists for.

WHAT IT DECIDES, AND WHY EACH ONE IS A DECISION AND NOT A STATISTIC

    a missing `#close`      THE POWER-CUT SIGNATURE. Every orderly end to a file
                            — rotation, shutdown, the VCC emergency close —
                            writes `#close` as its last line. So a file without
                            one was cut, and the manual bench criterion in
                            tests/hil/HIL.md ("parses as valid CSV up to the last
                            line") becomes something a script can answer. This is
                            what makes the §10.7 power-loss procedure mechanical.

                            Since F2c the next boot seals such a file itself:
                            the torn tail cut back, then `#close,…,recovered`.
                            That is a closed file — reported as `close recovered
                            (power cut)` — and only one the boot could not reach
                            (older than the three newest, or a failed seal) still
                            reads as MISSING.

    a torn trailing line    Expected after a power cut, and harmless: the
                            formatter never emits a bare newline except the line
                            terminator, so exactly one partial line can exist and
                            everything before it is sound. Reported as `torn`,
                            not as a parse error.

    `#drop` markers         A gap in the traffic that the logger knows about. The
                            counters stay separate on purpose: `ring` is a
                            producer that found the logger's ring full, `tap:<x>`
                            is the gateway's RX ISR that found a tap ring full,
                            `text` is a log line that found the text ring full.
                            `ring_shutdown`, `text_shutdown` and `tap_shutdown:<x>`
                            are entries still queued when the close stopped
                            draining (emergency budget spent), discarded counted.
                            They name different bottlenecks with different fixes,
                            so this never sums them.

    `#gap` markers          Retention's in-band statement that whole SEALED
                            chunks were deleted off the card before anything
                            collected them (design §7). A different loss from a
                            `#drop` in both unit and cause — files, not records —
                            so it is reported apart and never summed with one.

                            `first_seq`/`last_seq` are the ENDPOINTS OF THE
                            WINDOW retention emptied, in the order it emptied it
                            (`collection_policy.h take_pending_discards()`), and
                            never a promise that every seq between them is
                            missing. `chunks` is how many actually went away.
                            When `chunks != span` the window is PUNCTURED: the
                            seqs inside it that are not among those `chunks` were
                            collected safely and are sitting in the archive. This
                            reader therefore states the loss and the window as two
                            separate numbers. Over-reporting loss is the one thing
                            the marker exists to prevent, so the span is never
                            printed as a chunk count.

                            The endpoints are unsorted on purpose, so `first >
                            last` is a legal window that wrapped `seq` at
                            10 000 000 — three seqs wide, not the whole card.

    a malformed line        Anywhere other than the very end, this is a real
                            defect — a formatter bug, or a card that returned
                            garbage. It is the finding the exit status is for.

    a format it does not    Refused BY NAME, not parsed — and **v1 is one of
    know                    them**. v2 changed the stamp column's base and
                            dropped `dlc`, so a v1 line and a v2 line are both
                            well-formed CSV and mean different things; there is no
                            version-blind reading that is not a guess. A reader
                            that only printed the version would hand the wrong
                            parser a file and report every record "malformed",
                            which reads exactly like a corrupt card and sends
                            someone hunting a hardware fault that is not there.
                            Exits 2, the same as a file that cannot be read,
                            because that is what it is.

THE LINE (spec §6 F1a/F1h)

    <K><tag><flags>,t,id,data         C1x,1068,1A2,0011223344556677
    X<level>,t,tag,message            XI,72,sd_logger,records=4120

    Every number on a stream line is **uppercase hex**. `t` is the stamp column:
    `@<hex>` is an absolute µs anchor, a bare `<hex>` is the step from the
    previous stream line of the same file. The chain runs over every record and
    text line in file order; timed `#` meta lines carry `@<hex>` absolutes and
    stay outside it, so a reader that skips `#drop` still decodes the records
    after it. `#utc` is the exception by design: its two bare 64-bit hex values
    are a boot-time/UTC correspondence pair, not stamp-column encodings.
    Every chunk anchors its own first stream line, so a chunk pulled off the
    collection server decodes without the chunks around it.

    There is no `dlc` column: it is `len(data)/2`, which is where it always came
    from. Meta lines keep decimal counts and seqs, because those match the decimal
    in a filename and in a stats line.

    Everything this reader reports on the boot-time axis — spans, `#gap` and
    `#drop` times, extracted CSV — is in absolute decimal µs. When present,
    `#utc` adds a second UTC axis rather than replacing that one.

    `#clock,@<t>,<utc_hex>,<basis>,<src>[,<detail>]` (docs/sd_logger-clock-spec.md)
    states the file's wall clock and what it is worth: `utc` a reading, `drift` a
    reading that ran through deep sleep, `est` a lower bound. `check` prints it and,
    when a reading follows a worse statement, how far that statement was off.
    `extract` keeps `utc_us` for readings (`#utc`) only; `--estimates` appends
    `utc_best_us,utc_basis` from the best statement in scope.

    `#ident,id=…,mac=…,date=…,clock=…,build=…,elf=…,cfg=…[,project=…][,card=…]`
    (spec §6 F1j) names the device, the build and the date a file was written
    with, because a chunk name does not: `seq` is per card. `check` prints it;
    `date` is shown with its `clock` basis, so an `est` date reads as the lower
    bound it is. Files written before it existed simply have none.

Usage:
    script/sdlog.py check   L0000007.LOG [...]      # verdict per file, exit 1 on a defect
    script/sdlog.py check   /Volumes/SD/*.LOG       # a whole card
    script/sdlog.py extract L0000007.LOG --type C   # one type as a plain CSV
    script/sdlog.py extract L0000007.LOG --type C --label seg1 --shed
    script/sdlog.py extract L0000007.LOG --type C --estimates   # + best-known UTC
    script/sdlog.py head    L0000007.LOG            # just the #src/#types header

Exit status: 0 clean, 1 a defect was found (malformed line, or a `#drop`/`#gap`
with --strict), 2 a file could not be read. A missing `#close` on its own is
reported but does not fail — pulling the power is a *test*, and the expected
result of it. A `#gap` does not fail by default either, and for the same kind of
reason: a card that ran long enough for retention to fire is a working card doing
what the design asks of it, and the file it left behind is intact.
"""

from __future__ import annotations

import argparse
from collections.abc import Iterator
from dataclasses import dataclass, field
from datetime import UTC, datetime, timedelta
from pathlib import Path
import sys

# Type letters and their field counts, from spec §6 F1a/F1c. A record line is one
# layout for every bus, which is the whole point of the type letter: one parser
# covers CAN, LIN, user and (later) isotp.
RECORD_KINDS = {"C", "L", "U", "I"}
RECORD_FIELDS = 4  # <K><tag><flags>,t,id,data
TEXT_FIELDS = 4  # X<level>,t,tag,message

# Lowercase and `~`, never a hex digit — which is what makes the leading token
# self-delimiting (spec §6 F1a). v1's `-` for "no flags" is gone with the column it
# padded: no flags now means no characters.
FLAG_LETTERS = set("xrts~")

# The write formats this reader understands (`components/sd_logger/log_format.h`
# SD_LOG_FORMAT_VERSION). Exactly one, and that is deliberate: v1 wrote a decimal
# absolute stamp and a `dlc` column, so a v1 line parses perfectly as a v2 line and
# means something else. There is no version-blind reading of the two that is not a
# guess, so anything not in here is refused by name.
SUPPORTED_FORMAT_VERSIONS = (2,)

# Prefixes an absolute stamp; a bare number in that column is a step.
ANCHOR_MARK = "@"

# Every number on a stream line is uppercase hex. Lowercase is not accepted: the
# formatter cannot emit it, so taking it would hide a real defect the same way
# `int()` accepting '+1' would.
HEX_DIGITS = set("0123456789ABCDEF")

# `data` holds at most 8 bytes, so at most 16 hex characters (F1a).
MAX_DATA_HEX = 16

# The `#close` reason the boot writes when it seals a file a power cut left
# without one (spec F2c, components/sd_logger/torn_seal.h). A complete, closed
# file — only the run that wrote it was cut.
CLOSE_RECOVERED = "recovered"

# `seq` wraps here (components/sd_logger/collection_policy.h SD_LOG_SEQ_MODULUS),
# which is why a `#gap` window's width is modular arithmetic and not subtraction.
SEQ_MODULUS = 10_000_000


@dataclass
class Source:
    """One `#src` line: what the file says a label means."""

    kind: str
    label: str
    tag: int
    origin: str
    detail: str


@dataclass
class Ident:
    """One `#ident` line (spec §6 F1j): key=value pairs, in the writer's order.

    Kept as a mapping rather than fixed attributes so a key added by a newer writer
    is carried along instead of refused — the line is extensible by design."""

    fields: dict[str, str]

    def get(self, key: str) -> str | None:
        return self.fields.get(key)

    @property
    def date_label(self) -> str:
        """`date` together with what it is worth. The writer never separates them, and
        neither does this: an `est` date printed bare would read as a reading."""
        date = self.fields.get("date", "-")
        clock = self.fields.get("clock", "none")
        if date == "-" or clock == "none":
            return "unknown (no clock statement)"
        basis = clock.split("/", 1)[0]
        if basis == "est":
            return f"{date} at least ({clock}: a lower bound, not a reading)"
        if basis == "drift":
            return f"{date} ({clock}: ran through deep sleep, may be minutes off)"
        return f"{date} ({clock})"


def parse_ident_line(line: str) -> Ident:
    """`#ident,k=v,…`. Every field must be `key=value` with a non-empty key; the
    value may be empty and may itself contain `=`. A field without `=` is not
    something the writer emits, so it is a malformed line, not a guess."""
    fields = line.split(",")
    if fields[0] != "#ident" or len(fields) < 2:
        raise ValueError("#ident needs key=value fields")
    parsed: dict[str, str] = {}
    for item in fields[1:]:
        key, sep, value = item.partition("=")
        if not sep or not key:
            raise ValueError(f"#ident field {item!r} is not key=value")
        if key in parsed:
            raise ValueError(f"#ident repeats key {key!r}")
        parsed[key] = value
    return Ident(parsed)


@dataclass
class Drop:
    t_us: int
    what: str
    delta: int
    total: int


class UtcAnchor:
    """The most recent boot-time/UTC correspondence, independent of `Chain`.

    `#utc` lines are metadata, not stamp-column anchors: they do not alter the
    boot-time delta chain.  They only let the reader project each subsequently
    decoded boot-relative timestamp onto a second, UTC axis.
    """

    def __init__(self) -> None:
        self.boot_us: int | None = None
        self.utc_us: int | None = None

    @property
    def valid(self) -> bool:
        return self.boot_us is not None and self.utc_us is not None

    def set(self, boot_us: int, utc_us: int) -> None:
        self.boot_us = boot_us
        self.utc_us = utc_us

    def resolve(self, record_boot_us: int) -> int | None:
        """Match utc_anchor.h's saturating correspondence arithmetic."""
        if not self.valid:
            return None
        assert self.boot_us is not None and self.utc_us is not None
        if record_boot_us >= self.boot_us:
            delta = record_boot_us - self.boot_us
            return min((1 << 64) - 1, self.utc_us + delta)
        return max(0, self.utc_us - (self.boot_us - record_boot_us))


CLOCK_BASES = {"utc": 3, "drift": 2, "est": 1}
# The pairing is part of the format (clock_basis.h, parse_clock_line): a source only ever
# comes with one basis, and only `card` and `sleep` carry a detail.
CLOCK_SOURCES = {
    "sync": "utc",
    "warm": "utc",
    "sleep": "drift",
    "card": "est",
    "build": "est",
}
# Two clocks sampled a moment apart, one possibly whole-second: the writer's own slack.
CLOCK_SLACK_US = 2_000_000


@dataclass
class ClockPoint:
    """One `#clock` statement (docs/sd_logger-clock-spec.md §4): an anchor pair plus what it is
    worth. `utc(b) = utc_us + (b - t_us)`; with `basis == "est"` that is a lower bound."""

    t_us: int
    utc_us: int
    basis: str
    src: str
    detail: int | None = None

    def resolve(self, boot_us: int) -> int:
        return max(0, min((1 << 64) - 1, self.utc_us + (boot_us - self.t_us)))

    @property
    def label(self) -> str:
        if self.detail is None:
            return f"{self.basis}/{self.src}"
        return f"{self.basis}/{self.src}:{self.detail}"


@dataclass
class ClockCorrection:
    """A reading that arrived after a worse statement: how far that statement was off at the
    moment of the reading. For `est` it is how long the device was really off, beyond what the
    floor assumed; for `drift` it is what the RC slow clock gained or lost while asleep."""

    t_us: int
    was: ClockPoint
    delta_us: int

    @property
    def backwards(self) -> bool:
        """C8: a reading below a lower bound. Either the clock source is wrong or the floor was."""
        return self.was.basis == "est" and self.delta_us < -CLOCK_SLACK_US


def parse_clock_line(line: str) -> ClockPoint:
    """Strict, like the writer's parser: anything `format_clock()` cannot produce is refused."""
    fields = line.split(",")
    if fields[0] != "#clock" or len(fields) not in (5, 6):
        raise ValueError("#clock needs @t, utc_us, basis, src[, detail]")
    t_us = _parse_abs_stamp(fields[1])
    utc_us = _parse_u64_x(fields[2])
    basis, src = fields[3], fields[4]
    if basis not in CLOCK_BASES or CLOCK_SOURCES.get(src) != basis:
        raise ValueError(
            f"#clock basis/src {basis}/{src} is not a pairing the writer emits"
        )
    detail = None
    if len(fields) == 6:
        if src not in ("card", "sleep"):
            raise ValueError(f"#clock src {src} carries no detail")
        detail = _parse_u(fields[5])
    elif src == "card":
        raise ValueError("#clock card floor without the seq it came from")
    return ClockPoint(t_us, utc_us, basis, src, detail)


class ClockState:
    """The best clock statement in scope, by the spec's reading rule: a later line overrides an
    earlier one of the same or a worse basis, never a better one. `#utc` counts as `utc/sync`, so
    files written before `#clock` existed read exactly as they did."""

    def __init__(self) -> None:
        self.current: ClockPoint | None = None
        self.first: ClockPoint | None = None
        self.corrections: list[ClockCorrection] = []
        self.lines = 0

    def offer(self, point: ClockPoint, from_clock_line: bool) -> None:
        if from_clock_line:
            self.lines += 1
            if self.first is None:
                self.first = point
        current = self.current
        if (
            current is not None
            and CLOCK_BASES[point.basis] < CLOCK_BASES[current.basis]
        ):
            return
        if current is not None and point.basis == "utc" and current.basis != "utc":
            self.corrections.append(
                ClockCorrection(
                    point.t_us, current, point.utc_us - current.resolve(point.t_us)
                )
            )
        self.current = point

    def resolve(self, boot_us: int) -> tuple[int, str] | None:
        if self.current is None:
            return None
        return self.current.resolve(boot_us), self.current.basis


@dataclass
class Gap:
    """One `#gap` line: the window retention emptied, and what it cost.

    `chunks` is the loss. `first_seq`/`last_seq` are only the two ends of the
    window, in the order retention emptied it — never a claim that everything
    between them went away. Keeping those two facts in separate fields is the
    whole point of the record; see the module docstring.
    """

    t_us: int
    chunks: int
    bytes: int
    first_seq: int
    last_seq: int

    @property
    def span(self) -> int:
        """How many seqs wide the window is. Wrap-aware: the endpoints are
        emitted unsorted, so `first > last` is a short window that crossed the
        `seq` wrap and not — as `last - first + 1` would have it — a negative
        one, nor, if they were sorted first, the entire card."""
        if self.last_seq >= self.first_seq:
            return self.last_seq - self.first_seq + 1
        return SEQ_MODULUS - self.first_seq + self.last_seq + 1

    @property
    def punctured(self) -> bool:
        """Fewer chunks discarded than the window is wide: some seqs inside it
        were collected before retention got to them and are in the archive. A
        punctured window must never be reported as a solid one."""
        return self.chunks != self.span


@dataclass
class Report:
    path: Path
    format_version: int | None = None
    seq: int | None = None
    esphome_version: str = ""
    sources: list[Source] = field(default_factory=list)
    counts: dict[str, int] = field(default_factory=dict)
    labels: dict[str, int] = field(default_factory=dict)
    drops: list[Drop] = field(default_factory=list)
    gaps: list[Gap] = field(default_factory=list)
    rotate_to: str = ""
    close_reason: str | None = None
    torn_tail: bool = False
    bad_lines: list[tuple[int, str]] = field(default_factory=list)
    first_t_us: int | None = None
    last_t_us: int | None = None
    first_utc_us: int | None = None
    last_utc_us: int | None = None
    origin: str | None = None
    idents: list[Ident] = field(default_factory=list)
    clock: ClockState = field(default_factory=ClockState)
    utc_anchor_count: int = 0
    total_lines: int = 0
    legacy: bool = False

    @property
    def dropped_total(self) -> int:
        return sum(drop.delta for drop in self.drops)

    @property
    def discarded_chunks_total(self) -> int:
        """Files retention deleted. Deliberately not summed with `dropped_total`:
        that one counts records a ring could not hold."""
        return sum(gap.chunks for gap in self.gaps)

    @property
    def discarded_bytes_total(self) -> int:
        """Bytes those files held. A day of retention at 148 KB/s overflows 32
        bits, so this stays a Python int and is never narrowed."""
        return sum(gap.bytes for gap in self.gaps)

    def label_for(self, tag: int, token: str) -> str:
        """What `#src` says this tag is called, else the token as written.

        The label moved off the record line into the header — stated once per file
        instead of ~3600 times a second — so resolving it is the reader's job now.
        An undeclared tag keeps its token rather than being dropped or renamed: that
        is the same D1 rule the writer follows, and it means a lambda calling
        `log_frame(9, …)` still shows up in the counts as `U9`."""
        for src in self.sources:
            if src.tag == tag:
                return src.label
        return token

    @property
    def unsupported_version(self) -> bool:
        """A `#sdlog` header naming a write format this reader does not have. The
        file is not broken and this reader is not the one to say anything else
        about it — nothing below the header was parsed."""
        return (
            self.format_version is not None
            and self.format_version not in SUPPORTED_FORMAT_VERSIONS
        )

    @property
    def clean(self) -> bool:
        """Malformed lines are a defect. A missing `#close` is a finding about the
        run, not about the file's integrity, so it is not counted here — and a
        `#drop` or a `#gap` is a finding about the run for the same reason."""
        return not self.bad_lines


def _parse_u(text: str) -> int:
    """Strict unsigned decimal. `int()` would accept '+1', ' 1' and '1_0'; the
    formatter emits none of those, so accepting them would hide a real defect."""
    if not text or not text.isdigit():
        raise ValueError(f"not a decimal number: {text!r}")
    return int(text)


def _parse_x(text: str) -> int:
    """Strict uppercase hex, the base of every number on a stream line. As strict as
    `_parse_u` and for the same reason: `int(text, 16)` takes '0x1A', '+1A' and
    lowercase, none of which the formatter can produce."""
    if not text or not set(text) <= HEX_DIGITS:
        raise ValueError(f"not an uppercase hex number: {text!r}")
    return int(text, 16)


def _parse_u64_x(text: str) -> int:
    """A bare 64-bit hex value, as used by `#utc` (not a stamp column)."""
    if len(text) > 16:
        raise ValueError(f"hex value exceeds 64 bits: {text!r}")
    return _parse_x(text)


def _parse_abs_stamp(text: str) -> int:
    """A meta line's timestamp: always absolute, so always anchor-marked."""
    if not text.startswith(ANCHOR_MARK):
        raise ValueError(f"meta timestamp {text!r} is not anchor-marked")
    return _parse_x(text[len(ANCHOR_MARK) :])


class Chain:
    """The stamp column, decoded to absolute µs (spec §6 F1h).

    `@<hex>` is an anchor and a bare `<hex>` is a step, so this carries one running
    value over every `C`/`L`/`U`/`I`/`X` line **in file order**, whatever type is
    being asked for.

    Meta lines are deliberately not fed through here. They carry an anchor-marked
    absolute and stay outside the chain, which is what lets a reader skip a `#drop`
    it does not care about and still decode the records after it — if they moved the
    chain, a reader that filters markers and one that does not would disagree about
    every timestamp after one.
    """

    def __init__(self) -> None:
        self.prev = 0
        self.started = False

    def read(self, text: str) -> int:
        """One stamp column to absolute µs, advancing the chain. Raises
        `ValueError` for anything the formatter cannot have written."""
        if text.startswith(ANCHOR_MARK):
            self.prev = _parse_x(text[len(ANCHOR_MARK) :])
            self.started = True
            return self.prev
        value = _parse_x(text)
        if not self.started:
            # Every chunk anchors its own first stream line, so a step with
            # nothing to step from means the anchor is gone. The times behind it
            # are unrecoverable, and reporting them as if they had been read would
            # put confident wrong numbers in front of someone.
            raise ValueError(f"delta timestamp {text!r} before any anchor")
        self.prev += value
        return self.prev


def split_token(token: str) -> tuple[str, int, str]:
    """The leading token `<K><tag><flags>` -> `(kind, tag, flags)`.

    `C1x` is CAN, source tag 1, extended. It is one token and not three columns
    because a comma only earns its place between fields whose width is not
    self-evident, and this one delimits itself: the tag is uppercase hex, the flag
    letters are lowercase or `~`, and the two alphabets do not overlap. So a reader
    takes hex characters until one is not, and everything left is flags — which is
    why `flags()` on the writing side is explicit that its alphabet is load-bearing.
    """
    kind = token[0]
    end = 1
    while end < len(token) and token[end] in HEX_DIGITS:
        end += 1
    tag = _parse_x(token[1:end])
    flags = token[end:]
    if not set(flags) <= FLAG_LETTERS:
        raise ValueError(f"unknown flag letters {flags!r} in token {token!r}")
    return kind, tag, flags


def _check_record(fields: list[str]) -> None:
    # The stamp column is checked by `Chain.read()`, which has to see every stream
    # line in order anyway — validating it twice would mean two places to keep the
    # anchor rule in. The token is checked by `split_token()`, for the same reason.
    if len(fields) != RECORD_FIELDS:
        raise ValueError(f"expected {RECORD_FIELDS} fields, got {len(fields)}")
    _parse_x(fields[2])  # id
    # The `dlc` column is gone (F1a): it was always `len(data)/2`, so the width is
    # the length and the only check left. An odd count is half a byte, which no
    # formatter can have produced.
    data = fields[3]
    if len(data) % 2:
        raise ValueError(f"data is {len(data)} hex chars, which is half a byte short")
    if len(data) > MAX_DATA_HEX:
        raise ValueError(f"data is {len(data) // 2} bytes, above the 8 a record holds")
    if data:
        _parse_x(data)


def _check_text(fields: list[str]) -> None:
    # The message is the last field and may contain commas, so it is never split.
    if len(fields) < TEXT_FIELDS:
        raise ValueError(f"expected at least {TEXT_FIELDS} fields, got {len(fields)}")
    # The level letter rides in the token, `X<level>`, so the token is two characters.
    if len(fields[0]) != 2:
        raise ValueError(
            f"a log line's token is X plus one level letter, got {fields[0]!r}"
        )


def parse_file(path: Path) -> Report:
    report = Report(path=path)
    # Absolute until the `#sdlog` header says otherwise, which it does on the very
    # first line: a file with no header at all is pre-v1 and was never delta-coded.
    chain = Chain()
    utc_anchor = UtcAnchor()
    raw = path.read_bytes()
    # Latin-1 never fails, and the format only ever escapes below 0x20 — bytes
    # >= 0x80 pass through so UTF-8 survives, and re-encoding it here would be
    # the one place a reader could corrupt what the card holds.
    text = raw.decode("latin-1")
    # A file cut by a power loss ends mid-line. Exactly one such line can exist,
    # because the formatter never writes a bare newline inside a line.
    ends_clean = text.endswith("\n")
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    elif lines:
        report.torn_tail = True

    for number, line in enumerate(lines, start=1):
        is_last = number == len(lines)
        if not line:
            continue
        report.total_lines += 1
        # The `#pad` line is spaces to the next sector boundary; it carries no
        # information and its length is deliberately large.
        if line.startswith("#pad,"):
            continue
        # An M1-era file: a bare `# t_us,source,…` legend and no `#sdlog` header.
        # That legend is the only version marker such a file carries, which is
        # why the `.CSV` -> `.LOG` rename was worth its small cost. Named rather
        # than parsed — this reader is not a v0 parser, and walking a whole
        # pre-v1 file to call every line malformed would be noise, not a finding.
        if number == 1 and line.startswith("# "):
            report.legacy = True
            return report
        try:
            if line.startswith("#"):
                _parse_meta(report, line, utc_anchor)
                if report.unsupported_version:
                    # Named, never parsed. Walking another format with this parser
                    # calls every record line malformed, and a wall of malformed
                    # lines reads as a card that returned garbage.
                    return report
                continue
            fields = line.split(",")
            kind = fields[0][0] if fields[0] else ""
            # The stamp comes first, and off *every* stream line: the chain is only
            # in step if it saw them all, so a line whose other fields are broken
            # still contributes its step. That is exactly what the writer did — it
            # advanced the chain when it wrote the line, not when the line turned
            # out to be well-formed.
            t_us = 0
            if kind in RECORD_KINDS or kind == "X":
                if len(fields) < 2:
                    raise ValueError(f"expected at least 2 fields, got {len(fields)}")
                t_us = chain.read(fields[1])
            if kind in RECORD_KINDS:
                _, tag, _flags = split_token(fields[0])
                _check_record(fields)
                _note_time(report, t_us)
                _note_utc(report, utc_anchor.resolve(t_us))
                report.counts[kind] = report.counts.get(kind, 0) + 1
                # Counted under the name `#src` gives the tag, which is where the
                # label lives now: it is stated once per file instead of on every
                # line. A tag the header never declared is counted under the token
                # itself rather than dropped — the same D1 rule the writer follows.
                label = report.label_for(tag, fields[0])
                report.labels[label] = report.labels.get(label, 0) + 1
            elif kind == "X":
                _check_text(fields)
                _note_time(report, t_us)
                _note_utc(report, utc_anchor.resolve(t_us))
                report.counts["X"] = report.counts.get("X", 0) + 1
            else:
                raise ValueError(f"unknown type letter {kind!r}")
        except ValueError as err:
            if is_last and report.torn_tail:
                continue  # the expected torn line, already reported as such
            report.bad_lines.append((number, f"{err}: {line[:80]!r}"))

    if not ends_clean and not lines:
        report.torn_tail = True
    return report


def _note_time(report: Report, t_us: int) -> None:
    if report.first_t_us is None:
        report.first_t_us = t_us
    report.last_t_us = t_us


def _note_utc(report: Report, utc_us: int | None) -> None:
    """Record the UTC extent only for records after an anchor is in scope."""
    if utc_us is None:
        return
    if report.first_utc_us is None:
        report.first_utc_us = utc_us
    report.last_utc_us = utc_us


def _parse_meta(report: Report, line: str, utc_anchor: UtcAnchor) -> None:
    fields = line.split(",")
    head = fields[0]
    if head == "#sdlog":
        if len(fields) < 5:
            raise ValueError("truncated #sdlog header")
        report.format_version = _parse_u(fields[1])
        report.seq = _parse_u(fields[2])
        report.esphome_version = fields[4]
        # fields[3] is the open time, anchor-marked like every other meta stamp.
        # Checked only once the version is known to be one we read: a v1 header
        # carries a bare decimal there, and calling *that* a malformed line would be
        # the exact misdiagnosis the version check exists to prevent.
        if report.format_version in SUPPORTED_FORMAT_VERSIONS:
            _parse_abs_stamp(fields[3])
    elif head == "#src":
        if len(fields) < 6:
            raise ValueError("truncated #src line")
        report.sources.append(
            Source(
                kind=fields[1],
                label=fields[2],
                tag=_parse_x(fields[3]),
                origin=fields[4],
                detail=fields[5],
            )
        )
    elif head == "#drop":
        if len(fields) < 5:
            raise ValueError("truncated #drop line")
        report.drops.append(
            Drop(
                t_us=_parse_abs_stamp(fields[1]),
                what=fields[2],
                delta=_parse_u(fields[3]),
                total=_parse_u(fields[4]),
            )
        )
    elif head == "#gap":
        # Six fields, every one of them numeric and strict-unsigned: this marker is
        # the only record that the data it accounts for ever existed, so a line the
        # formatter cannot have produced is never half-read. Nothing is appended
        # until all five numbers have parsed.
        if len(fields) < 6:
            raise ValueError("truncated #gap line")
        report.gaps.append(
            Gap(
                t_us=_parse_abs_stamp(fields[1]),
                chunks=_parse_u(fields[2]),
                bytes=_parse_u(fields[3]),
                first_seq=_parse_u(fields[4]),
                last_seq=_parse_u(fields[5]),
            )
        )
    elif head == "#rotate":
        if len(fields) < 3:
            raise ValueError("truncated #rotate line")
        report.rotate_to = fields[2]
    elif head == "#close":
        if len(fields) < 3:
            raise ValueError("truncated #close line")
        report.close_reason = fields[2]
    elif head == "#utc":
        if len(fields) != 3:
            raise ValueError("#utc needs boot_us_anchor and utc_us")
        # Both are plain 64-bit values. In particular, do not pass these through
        # `_parse_abs_stamp()`: `@` belongs exclusively to the stamp column.
        utc_anchor.set(_parse_u64_x(fields[1]), _parse_u64_x(fields[2]))
        report.utc_anchor_count += 1
        report.clock.offer(
            ClockPoint(utc_anchor.boot_us, utc_anchor.utc_us, "utc", "sync"),
            from_clock_line=False,
        )
    elif head == "#clock":
        report.clock.offer(parse_clock_line(line), from_clock_line=True)
    elif head == "#ident":
        report.idents.append(parse_ident_line(line))
    elif head == "#origin":
        if len(fields) != 2:
            raise ValueError("#origin needs one string field")
        report.origin = fields[1]
    elif head in ("#types", "#flags", "#layout"):
        pass  # the legend; self-describing by construction
    else:
        # Meta lines are deliberately extensible. Older readers must continue to
        # parse a file after a newer writer adds information they do not use.
        pass


def _plural(count: int, noun: str) -> str:
    return noun if count == 1 else noun + "s"


def _bytes_human(count: int) -> str:
    """A byte total an operator can read at a glance. The exact number always stays
    printed next to it — a rounded one is a convenience, not evidence."""
    size = float(count)
    for unit in ("B", "KiB", "MiB", "GiB"):
        if size < 1024.0:
            return f"{size:.0f} {unit}" if unit == "B" else f"{size:.1f} {unit}"
        size /= 1024.0
    return f"{size:.1f} TiB"


def _gap_window(gap: Gap) -> str:
    """One window as the report states it: the two endpoints, plus — only when the
    window has a hole in it — how wide it actually is.

    The width is never spelled as a chunk count. A window that is three seqs wide
    after two chunks were discarded means the third was collected and is in the
    archive, so calling it "3 chunks" would report a loss that did not happen, and
    send someone hunting for a file that is not missing."""
    window = f"{gap.first_seq}..{gap.last_seq}"
    if not gap.punctured:
        return window
    return f"{window} (punctured: the window is {gap.span} seqs wide)"


def _duration(report: Report) -> str:
    if report.first_t_us is None or report.last_t_us is None:
        return "-"
    return f"{(report.last_t_us - report.first_t_us) / 1e6:.1f}s"


def _utc_iso8601(utc_us: int) -> str:
    """An operator-facing UTC value; retain microsecond precision when present."""
    try:
        value = datetime(1970, 1, 1, tzinfo=UTC) + timedelta(microseconds=utc_us)
    except OverflowError:
        # Saturation is intentional in the correspondence arithmetic. This is not
        # a realistic wall-clock date, but retain the exact evidence if it occurs.
        return f"{utc_us}us"
    return value.isoformat(timespec="microseconds").replace("+00:00", "Z")


def _seconds(us: int) -> str:
    return f"{us / 1e6:+.3f} s"


def _print_clock(clock: ClockState) -> None:
    """The file's time basis (clock spec C10). Only for files that carry `#clock`: one written
    before it existed keeps exactly the report it always had."""
    if not clock.lines or clock.first is None or clock.current is None:
        return
    shown = clock.first.label
    if clock.current.label != clock.first.label:
        shown += f" -> {clock.current.label}"
    if clock.first.src != "sync" or clock.current.basis != "utc":
        start = _utc_iso8601(clock.first.resolve(clock.first.t_us))
        bound = " (at least)" if clock.first.basis == "est" else ""
        shown += f", opened {start}{bound}"
    print(f"  clock  {shown}")
    for corr in clock.corrections:
        detail = f"  correction {_seconds(corr.delta_us)} against {corr.was.label}"
        if corr.was.src == "sleep" and corr.was.detail:
            per_day = corr.delta_us / 1e6 / corr.was.detail * 86400
            detail += f" ({per_day:+.1f} s per day slept)"
        elif corr.was.basis == "est" and not corr.backwards:
            detail += (
                " (time the floor could not see: power off, or a clock not yet synced)"
            )
        print(detail)
        if corr.backwards:
            print(
                f"  CLOCK  a reading landed {_seconds(-corr.delta_us)} before the lower bound"
                " — the clock source or the card floor is wrong"
            )


# The order `check` prints identity keys in; `date`/`clock` get their own line, and any key
# a newer writer adds is shown after these rather than dropped.
_IDENT_SHOWN = ("mac", "build", "elf", "cfg", "project", "card")


def _print_idents(idents: list[Ident]) -> None:
    """Which device and which build wrote the file, and when (spec F1j). One file
    normally has one `#ident`; a file that was appended to by a later boot has one
    per header, and each is shown — they may name different builds."""
    for ident in idents:
        shown = [ident.get("id") or "-"]
        shown += [
            f"{key}={ident.get(key)}"
            for key in _IDENT_SHOWN
            if ident.get(key) is not None
        ]
        known = (*_IDENT_SHOWN, "id", "date", "clock")
        shown += [
            f"{key}={value}" for key, value in ident.fields.items() if key not in known
        ]
        print(f"  ident  {' '.join(shown)}")
        print(f"  date   {ident.date_label}")


def print_report(report: Report, verbose: bool) -> None:
    name = report.path.name
    if report.legacy:
        print(f"{name}: format M1-era (.CSV legend, no #sdlog header) — not a v2 chunk")
    if report.unsupported_version:
        # One line and nothing else. Everything this function prints below is a
        # count of lines that were not read, and printing "no records, no drops"
        # about a file nobody parsed is worse than printing nothing.
        supported = ", ".join(f"v{v}" for v in SUPPORTED_FORMAT_VERSIONS)
        print(
            f"{name}: write format v{report.format_version}, which this reader does not know"
            f" (it reads {supported}) — nothing below the #sdlog header was parsed."
            " Update script/sdlog.py rather than reading the numbers off this file."
        )
        return
    kinds = (
        " ".join(f"{k}={v}" for k, v in sorted(report.counts.items())) or "no records"
    )
    summary = f"{name}: v{report.format_version} seq={report.seq} {kinds} span={_duration(report)}"
    if report.utc_anchor_count:
        utc_span = "-"
        if report.first_utc_us is not None and report.last_utc_us is not None:
            utc_span = f"{_utc_iso8601(report.first_utc_us)}..{_utc_iso8601(report.last_utc_us)}"
        summary += f" utc={utc_span}"
        if report.origin is not None:
            summary += f" origin={report.origin}"
    print(summary)

    # `origin` is useful even when the board was configured without a time source.
    # Keep the no-UTC summary byte-for-byte compatible, but do not discard that
    # identity in the less common origin-only configuration.
    if report.origin is not None and not report.utc_anchor_count:
        print(f"  origin {report.origin}")
    _print_idents(report.idents)
    _print_clock(report.clock)

    if verbose and report.sources:
        for src in report.sources:
            print(
                f"  src  {src.kind},{src.label} tag={src.tag} {src.origin} {src.detail}"
            )
    if verbose and report.labels:
        print(
            "  by label: "
            + " ".join(f"{k}={v}" for k, v in sorted(report.labels.items()))
        )

    # Never summed: three counters, three bottlenecks, three different fixes.
    if report.drops:
        by_what: dict[str, int] = {}
        for drop in report.drops:
            by_what[drop.what] = by_what.get(drop.what, 0) + drop.delta
        detail = " ".join(f"{what}={count}" for what, count in sorted(by_what.items()))
        print(f"  DROPS  {len(report.drops)} marker(s): {detail}")
        if verbose:
            for drop in report.drops:
                print(
                    f"    t={drop.t_us} {drop.what} +{drop.delta} (total {drop.total})"
                )
    else:
        print("  drops  none")

    # Never folded into DROPS: a drop is records a ring could not hold, a gap is
    # whole sealed files deleted off the card before anything collected them.
    # Different unit, different fix. The chunk count is the loss; the seq range is
    # only where the loss happened, and each window is listed on its own because
    # merging two of them would invent the span between them.
    if report.gaps:
        shown = [_gap_window(gap) for gap in report.gaps[:6]]
        if len(report.gaps) > 6:
            shown.append(f"... and {len(report.gaps) - 6} more")
        total = report.discarded_chunks_total
        print(
            f"  GAPS   {len(report.gaps)} {_plural(len(report.gaps), 'window')}:"
            f" {total} {_plural(total, 'chunk')} discarded,"
            f" {report.discarded_bytes_total} bytes ({_bytes_human(report.discarded_bytes_total)}),"
            f" seqs {', '.join(shown)}"
        )
        if verbose:
            for gap in report.gaps:
                print(
                    f"    t={gap.t_us} {gap.chunks} {_plural(gap.chunks, 'chunk')} discarded,"
                    f" {gap.bytes} bytes, seqs {_gap_window(gap)}"
                )
    else:
        print("  gaps   none")

    if report.close_reason is not None:
        extra = f" -> {report.rotate_to}" if report.rotate_to else ""
        if report.close_reason == CLOSE_RECOVERED:
            # Sealed by the next boot (spec F2c): a closed file, but the run itself was cut.
            extra += " (power cut)"
        print(f"  close  {report.close_reason}{extra}")
    else:
        # The one finding this whole file format gained a line for.
        print("  close  MISSING — the file was cut, i.e. power loss (or still open)")
    if report.torn_tail:
        print(
            "  tail   torn (one partial trailing line, discarded — expected after a cut)"
        )
    if report.bad_lines:
        print(f"  BAD    {len(report.bad_lines)} malformed line(s):")
        for number, why in report.bad_lines[:10]:
            print(f"    line {number}: {why}")
        if len(report.bad_lines) > 10:
            print(f"    ... and {len(report.bad_lines) - 10} more")


def cmd_check(args) -> int:
    status = 0
    for name in args.files:
        path = Path(name)
        try:
            report = parse_file(path)
        except OSError as err:
            print(f"{name}: cannot read ({err})", file=sys.stderr)
            status = max(status, 2)
            continue
        print_report(report, args.verbose)
        if report.unsupported_version:
            # 2, not 1: the file was not read, so there is no verdict to give about
            # it. Calling a newer format a defect would blame the card for the
            # reader being behind.
            status = max(status, 2)
            continue
        if not report.clean:
            status = max(status, 1)
        if args.strict and report.drops:
            status = max(status, 1)
        # A gap is a strictly larger loss than a drop — whole sealed chunks deleted
        # off the card and never collected, unrecoverable rather than merely absent
        # from one ring — so a gate that fails on the smaller loss and waves the
        # larger one through is backwards. The default still tolerates it: a card
        # that ran long enough for retention to fire is a working card, and the file
        # it left is intact.
        if args.strict and report.gaps:
            status = max(status, 1)
        if args.strict and report.close_reason is None:
            status = max(status, 1)
    return status


class ReadError(Exception):
    """A file this reader must stop on: the message says where and why."""


@dataclass
class StreamLine:
    """One `C`/`L`/`U`/`I`/`X` line with its stamp resolved.

    `t_us` is absolute boot-time µs, `utc_us` the UTC axis when a preceding `#utc`
    anchor resolves it, else None — readings only, never a `#clock` estimate.
    `fields` and `line` are the raw text, so a
    caller decides what a well-formed record is (extract and the decoder agree
    because they share this, not because they each re-implement the chain)."""

    kind: str
    t_us: int
    utc_us: int | None
    fields: list[str]
    line: str
    # (utc_us, basis) from the best `#clock`/`#utc` statement in scope; only filled in
    # by a reader built with `estimates=True` (clock spec C10), else None.
    utc_best: tuple[int, str] | None = None


class StreamReader:
    """Walk a v2 file's stream lines in order, resolving the stamp chain, the UTC
    anchor and the `#src` labels as they stream past.

    This is the one place `extract` and `sdlog_decode.py` read records from. It
    reads *every* stream line rather than only a wanted type: skipping the other
    types would drop their steps on the floor and put every later timestamp out by
    however much they came to. Stops at the one line a power cut can tear (no
    terminator), and raises `ReadError` where continuing would print wrong numbers.
    """

    def __init__(self, path: Path, estimates: bool = False) -> None:
        self.path = path
        # `#clock` is only parsed when asked for: a reader after readings (`extract`
        # without `--estimates`, the decoder) is not stopped by a line it never uses.
        self.estimates = estimates
        # tag -> label, filled in from `#src` as the header streams past. The record
        # lines carry the tag; the name lives in the header now.
        self.labels: dict[int, str] = {}

    def label(self, tag: int, token: str) -> str:
        return self.labels.get(tag, token)

    def __iter__(self) -> Iterator[StreamLine]:
        path = self.path
        chain = Chain()
        utc_anchor = UtcAnchor()
        clock = ClockState()
        with path.open("r", encoding="latin-1") as handle:
            for line in handle:
                # A line with no terminator is the one line a power cut can tear, and
                # it can only be the last. Defined by the missing newline rather than
                # by its content: a torn line is often still field-count-correct and
                # merely short a few payload bytes, which no field check would catch.
                if not line.endswith("\n"):
                    break
                line = line.rstrip("\n")
                if line.startswith("#"):
                    if line.startswith("#sdlog,"):
                        fields = line.split(",")
                        try:
                            version = (
                                int(fields[1])
                                if len(fields) > 1 and fields[1].isdigit()
                                else None
                            )
                        except ValueError:
                            # isdigit() also accepts superscripts; int() also has a size limit.
                            version = None
                        if version not in SUPPORTED_FORMAT_VERSIONS:
                            shown = (
                                f"v{version}"
                                if version is not None
                                else repr(fields[1][:16])
                            )
                            raise ReadError(
                                f"{path.name}: write format {shown}, which this reader does not know"
                                f" — refusing to extract rather than print wrong columns"
                            )
                    elif line.startswith("#src,"):
                        src = line.split(",")
                        if len(src) >= 4 and set(src[3]) <= HEX_DIGITS and src[3]:
                            self.labels[int(src[3], 16)] = src[2]
                    elif line.startswith("#utc,") or line == "#utc":
                        fields = line.split(",")
                        if len(fields) != 3:
                            raise ReadError(
                                f"{path.name}: unreadable #utc line, extract stops here"
                            )
                        try:
                            utc_anchor.set(
                                _parse_u64_x(fields[1]), _parse_u64_x(fields[2])
                            )
                        except ValueError:
                            raise ReadError(
                                f"{path.name}: unreadable #utc line, extract stops here"
                            ) from None
                        clock.offer(
                            ClockPoint(
                                utc_anchor.boot_us, utc_anchor.utc_us, "utc", "sync"
                            ),
                            False,
                        )
                    elif line.startswith("#clock,") and self.estimates:
                        try:
                            clock.offer(parse_clock_line(line), True)
                        except ValueError:
                            raise ReadError(
                                f"{path.name}: unreadable #clock line, extract stops here"
                            ) from None
                    continue
                fields = line.split(",")
                kind = fields[0][0] if fields[0] else ""
                if kind not in RECORD_KINDS and kind != "X":
                    continue
                try:
                    t_us = chain.read(fields[1]) if len(fields) > 1 else None
                except ValueError:
                    # A stamp the formatter cannot have written. `check` is the command
                    # that reports that; here the honest move is to stop, because the
                    # chain could not take its step and every timestamp after this line
                    # is adrift by an unknown amount. Printing those is the one thing
                    # worse than printing nothing.
                    raise ReadError(
                        f"{path.name}: unreadable stamp column, extract stops here"
                    ) from None
                if t_us is None:
                    continue
                best = clock.resolve(t_us) if self.estimates else None
                yield StreamLine(
                    kind, t_us, utc_anchor.resolve(t_us), fields, line, best
                )


def cmd_extract(args) -> int:
    """One type as a plain single-schema CSV — what a spreadsheet or pandas wants,
    without the typed-line dispatch getting in the way.

    The `t_us` column is **absolute decimal boot-time µs**; the appended `utc_us`
    column is decimal epoch µs when a preceding `#utc` anchor resolves it, else
    blank. `dlc` is put back: the saving is in the file, not in what a caller gets
    out of it. The chain, UTC and label resolution live in `StreamReader`.
    """
    path = Path(args.file)
    wanted = args.type.upper()
    estimates = getattr(args, "estimates", False)
    record_header = "t_us,label,id_hex,flags,dlc,data_hex,utc_us"
    header = {
        "C": record_header,
        "L": record_header,
        "U": record_header,
        "I": record_header,
        "X": "t_us,level,tag,message,utc_us",
    }.get(wanted)
    if header is None:
        print(f"unknown type {args.type!r} (use C, L, U, I or X)", file=sys.stderr)
        return 2
    if estimates:
        # Opt-in, appended: `utc_us` stays readings only, so no existing consumer starts reading
        # a lower bound or a minutes-off sleep clock as a measurement (clock spec C10).
        header += ",utc_best_us,utc_basis"
    printed_header = False
    reader = StreamReader(path, estimates=estimates)
    try:
        for stream in reader:
            if stream.kind != wanted:
                continue
            fields = stream.fields
            utc_column = "" if stream.utc_us is None else str(stream.utc_us)
            if estimates:
                best = stream.utc_best
                utc_column += ",," if best is None else f",{best[0]},{best[1]}"
            label = None
            if wanted in RECORD_KINDS:
                if len(fields) != RECORD_FIELDS:
                    continue
                try:
                    _, tag, flags = split_token(fields[0])
                except ValueError:
                    continue
                label = reader.label(tag, fields[0])
                if args.label and label != args.label:
                    continue
                if args.shed and "s" not in flags:
                    continue
            elif len(fields) < TEXT_FIELDS:
                continue
            if not printed_header:
                # Held back until a line is known to be extractable, so a refused
                # file does not leave a lone header on stdout.
                printed_header = True
                if not args.no_header:
                    print(header)
            if wanted in RECORD_KINDS:
                # The columns the card no longer spends bytes on are put back here,
                # each from the one place it comes from: `label` out of `#src`, `dlc`
                # out of the data width, `flags` out of the token. They cost ~3600
                # lines a second on the card and nothing at all in a CSV, and a
                # spreadsheet wants them as columns.
                data = fields[3]
                print(
                    f"{stream.t_us},{label},{fields[2]},{flags or '-'},{len(data) // 2},{data},{utc_column}"
                )
                continue
            # An `X` line goes out as the level letter off the token, then everything
            # after the stamp verbatim: the message is the last field and may hold
            # commas, so it is never re-split.
            _, _, tail = stream.line.partition(",")[2].partition(",")
            print(f"{stream.t_us},{fields[0][1:]},{tail},{utc_column}")
    except ReadError as err:
        print(err, file=sys.stderr)
        return 2
    if not printed_header and not args.no_header:
        print(header)
    return 0


def cmd_head(args) -> int:
    """The header block only: what a card says about itself."""
    path = Path(args.file)
    with path.open("r", encoding="latin-1") as handle:
        for line in handle:
            if line.startswith("#pad,"):
                break
            if not line.startswith("#"):
                break
            sys.stdout.write(line)
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Read back an sd_logger card file (write format v2).",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    sub = parser.add_subparsers(dest="command", required=True)

    check = sub.add_parser(
        "check", help="parse-check, report drops and gaps, flag a missing #close"
    )
    check.add_argument("files", nargs="+")
    check.add_argument(
        "-v", "--verbose", action="store_true", help="per-source and per-marker detail"
    )
    check.add_argument(
        "--strict",
        action="store_true",
        help="also fail on any #drop or #gap marker, or a missing #close (for a CI/bench gate)",
    )
    check.set_defaults(func=cmd_check)

    extract = sub.add_parser("extract", help="one type as a plain CSV")
    extract.add_argument("file")
    extract.add_argument(
        "--type", default="C", help="type letter: C, L, U, I or X (default C)"
    )
    extract.add_argument("--label", help="only this source label")
    extract.add_argument(
        "--shed", action="store_true", help="only frames carrying the shed flag"
    )
    extract.add_argument("--no-header", action="store_true")
    extract.add_argument(
        "--estimates",
        action="store_true",
        help="append utc_best_us,utc_basis: the best #clock statement (utc, drift or est lower bound)",
    )
    extract.set_defaults(func=cmd_extract)

    head = sub.add_parser("head", help="print the file's own #src/#types header")
    head.add_argument("file")
    head.set_defaults(func=cmd_head)

    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
