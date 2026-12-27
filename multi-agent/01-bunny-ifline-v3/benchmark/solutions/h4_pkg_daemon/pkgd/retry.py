"""Retry classification and bounded exponential delay helpers."""

from __future__ import annotations

import random
import time
from email.utils import parsedate_to_datetime
from datetime import datetime, timezone

from .contracts import PermanentDownloadError, TransientDownloadError


TRANSIENT_STATUSES = frozenset({408, 425, 429, 500, 502, 503, 504})
PERMANENT_STATUSES = frozenset({400, 401, 403, 404, 405, 410, 422})


def classify_status(status: int, retry_after: str | None = None) -> None:
    """Return the exception appropriate for an HTTP response status."""
    if status in TRANSIENT_STATUSES:
        raise TransientDownloadError(
            f"http status {status}", retry_after=parse_retry_after(retry_after)
        )
    if status in PERMANENT_STATUSES:
        raise PermanentDownloadError(f"http status {status}")
    if status < 200 or status >= 300:
        raise PermanentDownloadError(f"unsupported http status {status}")


def parse_retry_after(value: str | None) -> float | None:
    if not value:
        return None
    try:
        return max(0.0, float(value))
    except ValueError:
        pass
    try:
        moment = parsedate_to_datetime(value)
        if moment.tzinfo is None:
            moment = moment.replace(tzinfo=timezone.utc)
        return max(0.0, (moment - datetime.now(timezone.utc)).total_seconds())
    except (TypeError, ValueError, OverflowError):
        return None


def retry_delay(
    attempt: int,
    base: float,
    maximum: float,
    retry_after: float | None = None,
) -> float:
    """Compute a bounded delay with jitter for a one-based attempt number."""
    ceiling = min(maximum, base * (2 ** max(0, attempt - 1)))
    if retry_after is not None:
        ceiling = min(maximum, max(ceiling, retry_after))
    return random.uniform(ceiling * 0.5, ceiling)


def pause(delay: float) -> None:
    if delay > 0:
        time.sleep(delay)
