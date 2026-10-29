"""Every board's result from the last distance calibration, for the page that
checks them: what it measured, how many of the ten chirps it heard and how many
of those agreed, and whether someone looked at a doubtful one and let it stand.

Fed by the master's chirp_distance lines, one per board as its batch finishes.
A full run starts over; measuring a few boards again replaces just theirs.
"""

import json
import logging
import os
import time

logger = logging.getLogger("sparkles")


class DistanceResults:
    def __init__(self, path: str):
        self.path = path
        self.boards = {}      # boardId -> {distance, kept, chirps, at, accepted, [manual]}
        self.started = None   # when the last full run began
        self._load()

    def _load(self):
        try:
            with open(self.path) as f:
                data = json.load(f)
            self.started = data.get("started")
            self.boards = {int(k): v for k, v in data.get("boards", {}).items()}
        except FileNotFoundError:
            pass
        except Exception as exc:
            logger.warning("Could not read %s: %s", self.path, exc)

    def _save(self):
        tmp = self.path + ".tmp"
        try:
            with open(tmp, "w") as f:
                json.dump(self.snapshot(), f)
            os.replace(tmp, self.path)
        except Exception as exc:
            logger.warning("Could not write %s: %s", self.path, exc)

    def begin_full_run(self):
        """Every board is measured again, the ones let stand included."""
        self.boards.clear()
        self.started = time.time()
        self._save()

    def record(self, board_id, distance, kept, chirps):
        self.boards[int(board_id)] = {
            "distance": float(distance or 0.0),
            "kept": int(kept or 0),
            "chirps": int(chirps or 0),
            "at": time.time(),
            "accepted": False,
        }
        self._save()

    def accept(self, board_id: int, accepted: bool = True):
        """Let a doubtful distance stand. A board without any result keeps the
        distance it had, so there is still something to accept."""
        entry = self.boards.setdefault(int(board_id), {
            "distance": 0.0, "kept": 0, "chirps": 0, "at": None, "accepted": False,
        })
        entry["accepted"] = bool(accepted)
        self._save()

    def set_by_hand(self, board_id: int, distance: float):
        """A distance typed in replaces whatever the chirps made of it, until the
        board is measured again."""
        self.boards[int(board_id)] = {
            "distance": float(distance), "kept": 0, "chirps": 0,
            "at": time.time(), "accepted": False, "manual": True,
        }
        self._save()

    def clear(self):
        """Board ids are positions in the master's list and shift when one is
        removed, so the results no longer belong to the boards they name."""
        self.boards.clear()
        self.started = None
        self._save()

    def snapshot(self) -> dict:
        return {"started": self.started,
                "boards": {str(k): v for k, v in sorted(self.boards.items())}}
