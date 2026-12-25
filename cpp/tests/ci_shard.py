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
    "rotation_gamma": 345, "live_robust_noisy_picture": 300, "generator_roundtrip": 230, "live_cuts": 220,
    "coherence": 205, "decklink_stepped": 200, "interlaced": 175, "glass": 170, "rotation_large": 170,
    "loopback": 165, "rotation_small": 165, "blits_live": 160, "live_early_left": 150, "live_dropouts_mute": 110,
    "live_robust_stream_stops": 95, "live_robust_dropout_recovery": 65, "live_robust_tone_switch": 60,
    "live_dropouts_black": 60, "background": 57, "live_dropouts_swap": 54, "live_dropouts_start": 50,
    "format_change_two_inputs": 125, "format_change_service": 110, "format_change_card": 14,
    "reference_vectors": 38, "reference_analysis": 36, "live_replay": 33, "transport": 28, "qr_beacon": 27,
    "live_robust_lost_picture": 27, "live_stability": 26, "live_robust_voice_idents": 23, "live_dropouts_shift": 21,
    "live_robust_noisy_audio": 18, "live_robust_damaged_picture": 18, "live_robust_old_rows": 60, "live_robust_odd_channels": 18, "voice": 18, "blits": 14,
    # Alone on the machine (RUN_SERIAL), so they count twice.
    "service": 350, "decklink_realtime": 170, "web": 28, "timed_send": 17, "source_switch": 160,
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
