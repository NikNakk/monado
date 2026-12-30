# SPDX-License-Identifier: BSL-1.0
"""Match TXR's replay capability check against the installed ARM64 service."""
import sys
from pathlib import Path

required = (
    "P_OVERRIDE_ACTIVE_CONFIG", "REMOTE_REPLAY_FRAMES", "REMOTE_REPLAY_CURSOR",
    "REMOTE_REPLAY_APP_DIR", "REMOTE_REPLAY_READY", "REMOTE_REPLAY_WARMUP",
    "REMOTE_REPLAY_GAZE", "REMOTE_CONTROLLERS", "PSVR2_REPLAY_REMOTE_PORT",
    "XRT_COMPOSITOR_FORCE_DEBUG_IMAGE", "XRT_COMPOSITOR_NULL", "SIMULATED_DESKTOP",
    "XRT_COMPOSITOR_DEPTH_MESH", "XRT_COMPOSITOR_ASW_MOTION", "U_PACING_APP_ASW_MODE",
)
service = Path(sys.argv[1]).read_bytes()
missing = [name for name in required if name.encode("ascii") not in service]
if missing:
    sys.exit("Missing Monado replay options: " + ", ".join(missing))
print("Verified installed Monado service replay options:", ", ".join(required))
