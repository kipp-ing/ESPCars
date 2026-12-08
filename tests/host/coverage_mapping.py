"""Preserve production line origins through host extraction, without #line directives."""

import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def write_mapped(path, text):
    """Write an extract and its line map, including wholly synthetic fragments."""
    MappedText(text, getattr(text, "origins", {})).write(path)


class MappedText(str):
    """String fragments with origins for real lines; synthetic lines have no origin."""

    __slots__ = ("origins",)

    def __new__(cls, text="", origins=None):
        value = super().__new__(cls, text)
        value.origins = origins or {}
        return value

    @classmethod
    def read(cls, path):
        text = path.read_text()
        filename = str(path.resolve().relative_to(ROOT))
        return cls(
            text, {i: (filename, i) for i in range(1, len(text.splitlines()) + 1)}
        )

    def __getitem__(self, key):
        result = super().__getitem__(key)
        if not isinstance(key, slice):
            return result
        start, _, step = key.indices(len(self))
        if step != 1:
            raise ValueError("Mapped extraction requires contiguous slices")
        offset = str(self)[:start].count("\n") if start else 0
        lines = result.splitlines()
        return MappedText(
            result,
            {
                i: self.origins[i + offset]
                for i in range(1, len(lines) + 1)
                if i + offset in self.origins and lines[i - 1].strip()
            },
        )

    def __add__(self, other):
        offset = self.count("\n")
        origins = dict(self.origins)
        for line, origin in getattr(other, "origins", {}).items():
            target = line + offset
            if target in origins and origins[target] != origin:
                raise ValueError("Two production lines joined on one extract line")
            origins[target] = origin
        return MappedText(str(self) + str(other), origins)

    def __radd__(self, other):
        return MappedText(other) + self

    def replace(self, old, new, count=-1):
        if "\n" in old or "\n" in new:
            raise ValueError("Mapped replacements must preserve line boundaries")
        return MappedText(super().replace(old, new, count), self.origins)

    def splitlines(self, keepends=False):
        result = []
        offset = 0
        for line in str(self).splitlines(keepends=True):
            length = len(line) if keepends else len(line.rstrip("\r\n"))
            result.append(self[offset : offset + length])
            offset += len(line)
        return result

    def join(self, parts):
        result = MappedText()
        for i, part in enumerate(parts):
            if i:
                result += self
            result += part
        return result

    def write(self, path):
        path.write_text(str(self))
        path.with_name(path.name + ".map.json").write_text(
            json.dumps(self.origins) + "\n"
        )
