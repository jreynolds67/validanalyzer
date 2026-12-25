"""Print a ctest -R pattern with one machine's share of the tests.

    ctest --test-dir build/cpp -C Release --show-only=json-v1 | python ci_shard.py 2/4

Every test ctest knows lands on exactly one machine, listed below or not:
the seconds only balance the load. They are times on GitHub's Windows
machines with two tests at once; correct them when the machines drift apart.
"""
import json
import re
import sys

SECONDS = {
    "decklink": 265, "generator_roundtrip": 230, "coherence": 210, "live_cuts": 200, "interlaced": 160,
    "live_early_left": 160, "blits_live": 155, "glass": 140, "loopback": 140, "live_dropouts_mute": 72,
    "live_dropouts_black": 55, "background": 48, "live_dropouts_swap": 47, "live_replay": 35, "transport": 33,
    "qr_beacon": 31, "reference_vectors": 30, "live_dropouts_start": 28, "reference_analysis": 25,
    "live_stability": 25, "live_dropouts_shift": 20, "blits": 16, "voice": 13, "gap_edge": 7, "input_group": 6,
    "rotation_gamma": 400, "rotation_large": 260, "rotation_small": 255, "live_robust_noisy_picture": 360,
    "live_robust_stream_stops": 78, "live_robust_tone_switch": 66, "live_robust_dropout_recovery": 60,
    "live_robust_lost_picture": 37, "live_robust_voice_idents": 25, "live_robust_odd_channels": 23,
    "live_robust_noisy_audio": 17,
    # Alone on the machine (RUN_SERIAL), so they count twice.
    "service": 160, "web": 28, "timed_send": 16,
}
OTHER = 5


def share(names: list[str], count: int) -> list[list[str]]:
    """Longest first, each to the machine with the least to do."""
    shards: list[list[str]] = [[] for _ in range(count)]
    load = [0] * count
    for name in sorted(names, key=lambda n: (-SECONDS.get(n, OTHER), n)):
        i = load.index(min(load))
        shards[i].append(name)
        load[i] += SECONDS.get(name, OTHER)
    print("seconds per machine:", load, file=sys.stderr)
    return shards


def main() -> None:
    index, count = (int(x) for x in sys.argv[1].split("/"))
    names = [t["name"] for t in json.load(sys.stdin)["tests"]]
    if not names or not 1 <= index <= count:
        sys.exit("ci_shard: no tests, or no such machine")
    mine = share(names, count)[index - 1]
    if not mine:
        sys.exit("ci_shard: no tests for this machine")
    # No line end: Windows would leave a carriage return in the pattern.
    sys.stdout.write("^(" + "|".join(re.escape(n) for n in mine) + ")$")


if __name__ == "__main__":
    main()
