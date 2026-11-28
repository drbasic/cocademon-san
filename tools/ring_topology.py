"""Calibrated junction graph for the three-ring assembly."""

from dataclasses import dataclass


@dataclass(frozen=True)
class Arc:
    start: str
    end: str
    ring: int
    first: int
    last: int
    continuation: tuple[int, ...] = ()

    def pixels(self):
        step = 1 if self.first <= self.last else -1
        return tuple((self.ring, pixel) for pixel in range(self.first, self.last + step, step)) + tuple(
            (self.ring, pixel) for pixel in self.continuation
        )


# Addresses are (one-based ring, zero-based pixel).
SHARED_PIXELS = {
    "top": (2, 48),
    "bottom": (2, 120),
    "yellow": (3, 175),
    "violet": (3, 123),
    "green": (3, 149),
    "cyan": (3, 97),
}

# On this assembly the same address drives LEDs on both surfaces.
DUAL_SURFACE_PIXELS = frozenset({(3, 97)})

ARCS = {
    "outer": (
        Arc("top", "yellow", 1, 47, 24),
        Arc("top", "violet", 1, 48, 71),
        Arc("bottom", "yellow", 1, 0, 23),
        Arc("bottom", "violet", 1, 95, 72),
        Arc("green", "top", 2, 24, 48),
        Arc("cyan", "top", 2, 72, 48),
        Arc("green", "bottom", 2, 23, 0),
        Arc("cyan", "bottom", 2, 73, 96),
        Arc("yellow", "green", 3, 175, 149),
        Arc("violet", "green", 3, 123, 149),
        Arc("violet", "cyan", 3, 123, 97),
        Arc("yellow", "cyan", 3, 175, 199, (97,)),
    ),
    "inner": (
        Arc("top", "yellow", 1, 140, 161),
        Arc("top", "violet", 1, 139, 118),
        Arc("bottom", "yellow", 1, 183, 162),
        Arc("bottom", "violet", 1, 96, 117),
        Arc("green", "top", 2, 190, 167),
        Arc("cyan", "top", 2, 144, 167),
        Arc("green", "bottom", 2, 97, 120),
        Arc("cyan", "bottom", 2, 143, 120),
        Arc("yellow", "green", 3, 73, 48),
        Arc("violet", "green", 3, 24, 48),
        Arc("violet", "cyan", 3, 24, 0),
        Arc("yellow", "cyan", 3, 73, 97),
    ),
}

FACE_SIDES = (
    ("yellow", "green"),
    ("violet", "green"),
    ("violet", "cyan"),
    ("yellow", "cyan"),
)


def face_routes(surface):
    """Yield three connected arcs per face, clockwise in demo order."""
    arcs = {(arc.start, arc.end): arc for arc in ARCS[surface]}
    for pole in ("top", "bottom"):
        for first, second in FACE_SIDES:
            yield arcs[pole, first], arcs[first, second], arcs[second, pole]
