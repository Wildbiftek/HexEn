"""Generated display intervals for the offline replay tests."""
from functools import partial
from pathlib import Path
from unittest.mock import patch

from scripts import correction_plane_study as study


def synthetic_cadence(folder):
    path = Path(folder) / "synthetic.csv"
    path.write_text(
        "dropped,between_presents_ms,until_displayed_ms\n"
        "1,33,80\n0,0,0\n"
        + "".join(f"0,{interval},{lag}\n"
                  for interval, lag in [(40, 72), (33, 85), (50, 62), (42, 97)] * 6),
        encoding="ascii",
    )
    return patch.object(study, "load_recorded_cadence", partial(study.load_recorded_cadence, path))
