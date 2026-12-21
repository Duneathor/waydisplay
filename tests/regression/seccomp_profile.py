"""Generate the opt-in Docker profile from a pinned Moby release on the host."""
import hashlib
import json
from pathlib import Path
import sys
import urllib.request

# Moby profiles, seccomp/v0.3.0. Check the exact input before changing policy.
URL = ("https://raw.githubusercontent.com/moby/profiles/"
       "4b8214fc4971e06172938a1f1554ccff6647ee80/seccomp/default.json")
SHA256 = "6416b47770785a41ac59073cdc77d9fe98517df2799dc83ef207e622de3053f6"


def profile(data):
    if hashlib.sha256(data).hexdigest() != SHA256:
        raise ValueError("unexpected Moby seccomp profile checksum")
    result = json.loads(data)
    result["syscalls"].append({
        "names": ["io_uring_setup", "io_uring_enter", "io_uring_register"],
        "action": "SCMP_ACT_ALLOW",
    })
    return result


if __name__ == "__main__":
    with urllib.request.urlopen(URL, timeout=30) as response:
        Path(sys.argv[1]).write_text(json.dumps(profile(response.read()), indent=2) + "\n")
