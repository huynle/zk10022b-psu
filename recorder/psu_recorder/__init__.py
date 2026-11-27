"""Host-side recorder for the ZK10022B PSU controller (stdlib only)."""

__version__ = "0.1.0"

import logging as _logging

_logging.getLogger("psu_recorder").addHandler(_logging.NullHandler())
