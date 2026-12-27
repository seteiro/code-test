"""Plain-text table rendering for command-line status output."""

from __future__ import annotations

import unicodedata
from typing import Iterable, Sequence


def display_width(value: str) -> int:
    width = 0
    for char in value:
        if unicodedata.combining(char):
            continue
        width += 2 if unicodedata.east_asian_width(char) in {"W", "F"} else 1
    return width


def pad(value: str, width: int) -> str:
    return value + " " * max(0, width - display_width(value))


def render_table(headers: Sequence[str], rows: Iterable[Sequence[object]]) -> str:
    titles = [str(item) for item in headers]
    body = [[str(item) for item in row] for row in rows]
    column_count = len(titles)
    if any(len(row) != column_count for row in body):
        raise ValueError("table rows must match the header width")
    widths = [display_width(title) for title in titles]
    for row in body:
        for index, value in enumerate(row):
            widths[index] = max(widths[index], display_width(value))
    lines = ["  ".join(pad(title, widths[index]) for index, title in enumerate(titles))]
    lines.append("  ".join("-" * width for width in widths))
    for row in body:
        lines.append("  ".join(pad(value, widths[index]) for index, value in enumerate(row)))
    return "\n".join(lines)


def format_bytes(value: int) -> str:
    amount = float(value)
    units = ("B", "KiB", "MiB", "GiB", "TiB")
    for unit in units:
        if amount < 1024.0 or unit == units[-1]:
            if unit == "B":
                return f"{int(amount)} {unit}"
            return f"{amount:.1f} {unit}"
        amount /= 1024.0
    return f"{value} B"


def format_duration(seconds: float) -> str:
    if seconds < 1.0:
        return f"{seconds * 1000:.0f} ms"
    if seconds < 60.0:
        return f"{seconds:.2f} s"
    minutes, remainder = divmod(seconds, 60.0)
    return f"{int(minutes)}m {remainder:.1f}s"


def key_value_lines(values: dict[str, object]) -> str:
    if not values:
        return ""
    width = max(display_width(str(key)) for key in values)
    return "\n".join(f"{pad(str(key), width)}  {value}" for key, value in values.items())
