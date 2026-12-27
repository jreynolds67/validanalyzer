# Phone app and generator QR codes: handoff

This document is for an agent or developer picking up the work. It covers how the QR codes that
the phone lip-sync app and the hardware generator show are encoded, what each byte
is known or thought to mean, the sound and picture that go with them, and what the timing
measurements show.

Everything here was worked out from captured codes and audio. No vendor documentation or
software was used. Last updated 15 December 2026.

The next step is to build a generator and an analyzer that speak this format. Part 7 says what
each needs.

Parts 1 to 10 are the current state, and the place to start. Part 11, the evidence log, has the
individual tests in the order they were run, with the data behind each finding. Where the two
differ, parts 1 to 10 are right.

**Confidence labels**, used throughout:

- **Confirmed**: holds for every captured code or test it applies to.
- **Likely**: fits the data well, but has another possible explanation.
- **Guess**: an idea with little evidence yet.
- **Unknown**: no supported explanation.

## 1. Where things stand

**Solved.** (Confirmed)

- The codes are scrambled with a 16-bit shift register and a random per-code seed. The
  descrambler in part 2 decodes every one of several thousand captured codes, from four
  iOS devices and two hardware generators.
- Underneath is a small header, a device ID and type-length-value fields.
- One message in four carries a timestamp: nanoseconds since 1970 UTC, plus 2 clock status bytes.
- The device field gives the model, the OS version, the app version and the week and year the
  model was released.
- The device ID is a random value made when the phone app is installed. It survives restarts and
  changes on reinstall. On hardware generators it is the unit's network address.
- The tone burst in the phone app's sound is identical in every cycle and on every device. It carries
  no data.

**Partly understood.**

- Field 0a is the network type: `02` Wi-Fi, `80` offline, `01` on the generators. (Confirmed
  for `80`; Likely for the rest)
- Field 05 describes the screen. Its last byte is 85 on OLED and 70 on LCD. (Likely)
- The clock status bytes: `7f 80` means the phone app has no working time server, `xx 03` means
  synced. (Likely)
- Fields 04, 05 and 09 are fixed per model and differ between models, so they probably come
  from a table of models in the phone app. A receiver can't rely on a server to learn about new
  models, so any calibration has to travel in the code, and these fields are the best
  candidates. (Likely)

**Not understood.** What fields 04, 06 and 09 mean, the first clock status byte, and the
header bytes `01 00 0c`. Part 9 lists the open questions and the tests that would answer them.

**Timing, in short.** The embedded time is close to the first click of the phone app's sound, but by
a different amount on each model: -1 ms on an iPad Pro 10.5, about 42 ms on an iPhone 16 and
57 to 72 ms on an iPhone 16 Pro. The QR code carrying a time appears about half a second after
it. Two different Macs measured the same phone at the same moment to within about 1 ms for
sound and 13 ms for camera. (Part 6)

## 2. Reference decoder and test vectors

### Decoder

Complete, Python 3 only. Raw bytes are the QR payload in byte mode, numbered from 0.
`scramble(descramble(raw), raw[2], raw[:2]) == raw` held for all 3,615 captured phone app and
generator codes.

```python
def descramble(raw):
    """raw: the whole payload, starting b"GL" or b"MB". Returns plain bytes, from raw byte 3 on."""
    state = 0x092E ^ raw[2]                      # raw[2] is a random per-code seed
    plain = bytearray()
    for byte in raw[3:]:
        value = byte ^ (state & 0xFF)            # low 8 bits of a 16-bit state
        plain.append(value)
        state = (state >> 1) ^ (0xAB23 if state & 1 else 0)   # Galois shift right, mask 0xAB23
        state ^= value                           # the decoded byte feeds back in
    return bytes(plain)


def fields(plain):
    """Returns {type: data}. Each field is type, length (counting these 2 bytes), data."""
    found, i = {}, 9                             # plain 0-2 header, 3-8 device ID
    while i + 1 < len(plain) and plain[i]:
        length = plain[i + 1]
        if length < 2 or i + length > len(plain):
            raise ValueError("bad field length")
        found[plain[i]] = plain[i + 2 : i + length]
        i += length
    if any(plain[i:]):
        raise ValueError("bad padding")          # a misread code practically never gets past this
    return found


def scramble(plain, seed, magic=b"GL"):
    """The inverse: plain bytes (header, ID, fields, padding) to a payload. seed: 0-255, random."""
    state = 0x092E ^ seed
    raw = bytearray(magic + bytes([seed]))
    for value in plain:
        raw.append(value ^ (state & 0xFF))
        state = (state >> 1) ^ (0xAB23 if state & 1 else 0)
        state ^= value
    return bytes(raw)


def timestamp_ns(raw):
    """Nanoseconds since 1970 UTC, or None. 0 means the phone app has no time yet."""
    data = fields(descramble(raw)).get(2)
    return int.from_bytes(data[:8], "little") if data else None
```

Raw byte 3 is always raw byte 2 XOR `0x2f`, because plain byte 0 is always `01`. There is no
checksum: the field lengths and zero padding account for every byte, and that check is strict
enough.

### Test vectors

From an iPhone 16 Pro, 13 December. Its device ID `68 73 43 9a b9 b5` was retired when the phone app was
reinstalled on 15 December. All are captured codes. The last four are one full cycle, from 13
December.

| Case | Raw payload (hex) | Decoded |
|---|---|---|
| Synced timestamp | `474c133cbcd28bc96d4ec9b41405941e66c48e0506938f4d2786954710bbeb6af045221a07a0cbf159bf77ff0085ccf2f95f8c462332996f140a0521333a` | 02: 1797120398491801407 ns (2026-12-13T00:06:38.491801407Z), status `f1 03`. 03: `iPhone17,1`, 27.2.1, `12 10 ff ff 26 18` |
| NTP off | `474c705fae5b6c1985bab3096918651721236a68133a76d8afc2b7d67b2d202cd3773bb5731a163c1cbed48d393a300c068362b1fbdeefd4ea7519aff47a` | 02: 2026-12-13T00:10:10.202482531Z, status `7f 80` |
| No time yet | `474cb29dcf48c64c0cdd23c18d6abf7cbedfcce6f35a52caa66547ae47b3efe8b14680cb4c2608b3f84cad9215ac7b8ac5c1430281e352a977180c864302` | 02: 0, status `7f 80` |
| No timestamp | `474c3e11896bf4d5e309c934df656b2d41dd4d8fe8578be6739a4d05a1f3daed5509273098cce6731a8d6511ab763b3e1facd66b964b86c34221b3fafddd` | 09: `dd ab a9 00 00`. 0a: `02` |
| Cycle, message 1 | `474cc4ebf47659a0faa63d4e699851ab54cc26f3fdcd20391d9bb872298457345f3118876a35222691dbc5a68f61becbc663120927b0d8ecf6fb5e2f341a` | Fields 02 and 03 |
| Cycle, message 2 | `474c9db2fbd20b090dfe911849ae2d0e7344a25b82e272b97f1c8e47008040a050a8d46ab5799f6c361baed748a4d2e9578844a2518b66b37abd7d1d2db5` | 09: `dd ab a9 00 00`. 0a: `02` |
| Cycle, message 3 | `474c537c9cc283cd6f4fea064988dcd1870e16342af9d94f84422133baddcdc5418362313bbedfcc66b37abd7d9dedd54987e070389cce67100804028163` | 06: `17 00 4c 04 17 00 b0 04` |
| Cycle, message 4 | `474c341b8c4a47afde34f4096f9bc20922d549806795ca2f21150a7b4221b37abdfdddcdc54103a2510b2693ea7599ef54aa5589679048a45229b7f8fc7e` | 04: `02 6b 78 00 00 07 00`. 05: `6d ed 1e 32 55` |
| Tilt warning | `474c694681efa1af28c8b880e75f20abc7bcde68132a95e9d7c8e4f2799f6c361b2e1728148ac541836231bb7e3f3c1e8f64b2590f24924987e0f0783c1e` | Device ID all `ff`. 04: `02 38 95 00 00 07 00` |

The first one, step by step. State is the value before each byte.

| Raw byte | Plain | Raw | State | Plain value |
|---|---|---|---|---|
| 3 | 0 | `3c` | `093d` | `01` |
| 4 | 1 | `bc` | `afbc` | `00` |
| 5 | 2 | `d2` | `57de` | `0c` |
| 6-8 | 3-5 | `8b c9 6d` | | `68 73 43` |
| 9-11 | 6-8 | `4e c9 b4` | | `9a b9 b5` |
| 12 | 9 | `14` | `ae16` | `02`, field type |
| 13 | 10 | `05` | `5709` | `0c`, length 12 |
| 14-21 | 11-18 | | | `3f 57 b6 1a 7b a7 f0 18`, the time |
| 22-23 | 19-20 | `8f 4d` | | `f1 03`, status |
| 24 | 21 | `27` | `2f24` | `03`, the next field's type |

The Mac captured this code 553.2 ms after its embedded time.

Real generator codes aren't given, because their device ID and field 08 are the unit's network
address. Generator 2's plain message 2, with its ID replaced by `02 00 00 00 00 01`:
`01000c 020000000001 0317 4d61746368426f7800000000 010b01 1d02 1b10 0914 0409 0000000000ff00
0907 e100000000 0a03 01 00`. Scramble it with magic `MB` to make a generator-style code.

## 3. The code format

### Container

| | Phone app | Generator |
|---|---|---|
| Raw bytes 0-1 | `GL` | `MB` |
| Raw byte 2 | Random seed. All 256 values occur | Same |
| Length | Always 62 bytes, zero padded after the last field | 36 to 55 bytes, ending in one `00` |
| Scrambler | As in part 2 | Identical |

### Plain layout

| Plain bytes | Contents | Confidence |
|---|---|---|
| 0-2 | `01 00 0c` on every device and generator. Not a field: `00 0c` would overlap the next. Perhaps a format version | Unknown |
| 3-8 | Device ID, see below | Confirmed |
| 9 on | Fields: type, length (counting the type and length bytes), data | Confirmed |

**Device ID.** On iOS it looks random, stays the same across restarts and days, and changes
when the phone app is reinstalled (seen on two phones). So the phone app makes it at install and stores it. iOS
gives apps no hardware ID, and it matched none of about 13,000 hashes and encodings of the
serial numbers and other IDs. (Confirmed) On the generators it is a network hardware address,
with a Microchip Technology prefix on both units. (Confirmed) The tilt warning code uses all
`ff`.

### Message cycle

Each source shows four messages in turn, about a second each, then repeats. So a timestamp
arrives every 4 seconds. (Confirmed)

| Slot | Phone app | Generator |
|---|---|---|
| 1 | 02, 03 | 05, 08, 02, 0b (generator 2: 05, 02, 0c, 0b) |
| 2 | 09, 0a | 03, 04, 09, 0a |
| 3 | 06 | 03, 04, 09, 0a again |
| 4 | 04, 05 | 05, 08, 07 (generator 2: 05, 07, 0c) |

When the iOS device tilts too far, the phone app shows the tilt warning code instead. (Confirmed)

### Fields

| Type | Bytes of data | Contents | Confidence |
|---|---|---|---|
| 02 | 10 | Time, u64 little-endian nanoseconds since 1970 UTC, then 2 status bytes (part 6) | Confirmed |
| 03 | 21 | Device information, see below | See below |
| 04 | 7 | Phone app: `02`, a u32 little-endian number, `07 00`. Generators: `00 00 00 00 00 ff 00` | Unknown |
| 05 | 5 | Phone app: describes the screen. Generators: `09 10 06 23` and `13` or `14` | Likely for the phone app |
| 06 | 8 | Phone app only: four u16 little-endian, 23, 1100, 23, 1200, on every device | Unknown |
| 07 | 10 | Generators only: the time of the next field 02, sent about a second early, with status | Confirmed |
| 08 | 9 | Generator 1 only: `01` and an 8-byte network address in IPv6 interface-ID form | Likely |
| 09 | 5 | Phone app: `dd`, 2 bytes that differ by model, `00 00`. Generators: `e1 00 00 00 00` | Unknown |
| 0a | 1 | Network: `02` Wi-Fi, `80` offline, `01` generators (probably wired) | Confirmed for `80`, Likely for the rest |
| 0b | 1 | Generators only: a counter, one higher each cycle (1 to 7 on one, 0 to 5 on the other) | Likely |
| 0c | 2 | Generator 2 only: `16 23` | Unknown |

Types 01 and 0d on were never seen.

**Field 03, device information** (21 bytes):

| Bytes | Contents | Example, iPhone 16 Pro | Confidence |
|---|---|---|---|
| 0-11 | Model identifier, zero padded | `iPhone17,1` | Confirmed |
| 12-14 | OS version, one byte per part | `1b 02 01`, 27.2.1 | Confirmed |
| 15-16 | App version: 1.2 as `0x12`, then 16 | `12 10`, 1.2.16 | Likely: every device runs 1.2.16, and the generators fit the same reading |
| 17-18 | Unit serial on generators (3,295 and 4,123, u16 little-endian). The phone app sends `ff ff` | `ff ff` | Likely |
| 19-20 | Week and year (minus 2000) the model was released | `26 18`, week 38 of 2024 | Confirmed on four iOS models and both generators |

The phone app can't get a release date from iOS, so it probably has its own table of models.

### Values by device

All of these stayed the same through every test: restarts, reinstalls, Wi-Fi loss, rotation,
tilting, and every setting in the app. Only the device ID changes on reinstall.

| | iPhone 16 Pro | iPhone 17 Pro | iPhone 16 | iPad Pro 10.5 | Generator 1 | Generator 2 |
|---|---|---|---|---|---|---|
| Model | `iPhone17,1` | `iPhone18,1` | `iPhone17,3` | `iPad7,3` | the generator's own name | the generator's own name |
| OS or firmware | 27.2.1 | 27.2.0 | 26.4.2 | 17.7.11 | 1.11.1 | 1.11.1 |
| Software | 1.2.16 | 1.2.16 | 1.2.16 | 1.2.16 | 1.11.8 | 1.13.2 |
| Release week | 38, 2024 | 38, 2025 | 38, 2024 | 24, 2017 | 9, 2020 | 9, 2020 |
| 04 number | 30,827 | 30,318 | 33,981 | 101,221 | 0 | 0 |
| 05 | `6d ed 1e 32 55` | `6d ed 1e 32 55` | `71 f5 1e 32 55` | `03 04 1e 32 46` | `09 10 06 23 13` | `09 10 06 23 14` |
| 06 | 23, 1100, 23, 1200 | same | same | same | not sent | not sent |
| 09 | `dd ab a9 00 00` | `dd 04 b3 00 00` | `dd ff b8 00 00` | `dd 58 a9 00 00` | `e1 00 00 00 00` | same |
| Tilt warning code | | | | | | |
| 04 number | 38,200 on every phone that showed it, with an all-`ff` device ID | | | | | |

**What is known about the unknown fields:**

- **04.** The number differs by model, and is 0 on the generators and 38,200 in the tilt
  warning. As microseconds it would be 30.8, 30.3, 34.0 and 101.2 ms, which suggests a delay or
  calibration a receiver applies. It doesn't match the measured click-to-QR gap (part 6). Click
  offset plus field 04 came to about 100 ms in several runs, but 88 ms in the latest. (Guess)
  The leading `02` may be the platform, as the generators have `00`. (Guess)
- **05.** The 16 Pro and 17 Pro share a 6.3-inch, 460 ppi OLED screen and have identical values.
  The iPhone 16 differs only in the first two bytes. Those could be size or ProMotion, which
  split these phones the same way. An iPhone 15 Pro, with the iPhone 16's size and ProMotion,
  would tell them apart. The middle bytes 30, 50 are shared by all iOS devices. (Likely that it's
  the screen; Unknown how)
- **06.** The only field with round numbers, the same everywhere, and not sent by generators. An
  app constant. (Likely)
- **09.** Only the middle two bytes differ by model, and they differ even between the 16 Pro and
  17 Pro, so not the screen. (Unknown)

## 4. The phone app's whole signal

A receiver sees more than the QR code. The phone app repeats this every 4 seconds or so. T is the time
embedded in field 02.

| Time from T | Picture | Sound |
|---|---|---|
| About -0.5 s | QR changes to message 4 (fields 04, 05) | Silence |
| -67 to +67 ms | Whole screen fades toward grey and back, centred on T | |
| 0 to 150 ms | | 7 clicks, 25 ms apart. The first click is T |
| 200 to 1000 ms | | 800 ms tone burst |
| About +0.5 s | QR changes to message 1 (fields 02 and 03, carrying T) | |
| About +1.5, +2.5 s | Messages 2 (09, 0a) and 3 (06) | Silence until the next cycle |

The QR timing comes from the Mac captures: each message is first seen 0.55, 1.55, 2.55 and
3.55 s after T, which includes about 50 ms of camera delay. (Confirmed on the iPad and iPhone 17
Pro) So each code changes about half a second away from the fade, and the timestamp is shown
after the event it marks, never during it.

The rest is from Jack's earlier measurements of a screen recording (ReplayKit) and a webcam
recording of an iPhone, app version unknown:

**Fade.** Every pixel blends toward a uniform grey of about 26% (code 67 of 255):
value × (1 - α) + grey × α. α follows a raised cosine (Hann) about 134 ms wide in full, which is
8 frames at 60 Hz, peaking at 0.79 to 0.81. On the screen recording the first click landed 0.0
to 1.1 ms after the fade centre, so the design anchor appears to be "first click at fade centre".
(Confirmed on the screen recording; how the light and sound leave a real phone is the per-model
question in part 6)

**Clicks.** 7 clicks at 0, 25, 50 ... 150 ms. Each is a bipolar wavelet about 0.5 ms long, with
its energy around 3 to 5 kHz, peaking near full scale. The spacing holds to about 0.03 ms.

**Burst.** From 200.3 ms to 1000 ms after the first click, continuous, about -10.6 dBFS RMS. 32
slots of 25 ms. Each slot has exactly three tones from a grid of 46, tone n being
800 + 140.67 n Hz (800 to 7130 Hz). The pattern is the same in every cycle, on every device,
and in recordings months apart, so it carries no data. It probably identifies the signal as
the phone app. (Confirmed) The 32 slots, as three tone numbers each:

    0/1/2     0/5/6     3/23/27   9/15/25   4/24/27   2/32/33   10/21/28  1/27/29
    1/31/33   5/42/44   4/15/20   10/38/43  2/28/29   2/36/37   13/34/44  4/31/36
    5/42/44   12/34/45  8/36/43   13/22/24  2/23/26   8/21/30   2/31/34   4/18/21
    6/10/11   6/41/44   6/23/30   3/33/37   4/40/43   3/25/29   8/20/27   1/19/21

Phases and exact levels within the burst weren't measured. Tone frequencies are good to about a
hertz.

**Screen layout**, on the iPhone: the QR code on the left, then the maker's logo, two lines of
text (the product's name by default, user-settable), and "Net:" and "NTP: 3/5" status. The
text and status are not in the code.

**Tilt warning.** When the device tilts too far, the phone app replaces the QR code with the tilt
warning code in part 2.

## 5. What doesn't explain the fields

Each was tested and ruled out. (Confirmed for the methods given)

- **Anything that changes**: storage, battery, uptime, volume, brightness, angle, rotation,
  haptics, the display text and the orientation icon setting. None changed a field.
- **Model specifications**: memory, processor cores, screen scale, pixels per inch, screen size
  in pixels or points, refresh rate and peak brightness don't match fields 04, 05 or 09.
- **Hardware IDs**: serial numbers, Wi-Fi and Bluetooth addresses, IMEIs, EID, ICCID and model
  numbers, through about 13,000 combinations of CRC-8, CRC-16, CRC-32, CRC-32C, Adler-32, FNV-1a,
  MD5, SHA-1, SHA-256, sums and XOR, as text, UTF-16 and base-34 and base-36 numbers. No match
  of more than chance.
- **Floats**, half or single, give nothing sensible in any field.
- **A checksum** anywhere in the code. There is none.
- **The sound as a data channel**: the burst is identical every cycle and on every device.
- **The NTP count on the phone app's screen** ("NTP: 3/5") is not in the code.
- One coincidence to know about: the iPhone 16 Pro's field 04 is 30,827 and its free storage was
  30.8 GB. It held on two different days while free space changed, and the iPad's doesn't fit, so
  it's chance. (Likely)

## 6. Timing and clocks

### Clock status bytes

The 2 bytes after the time in field 02.

| Value | When | Meaning |
|---|---|---|
| `7f 80` | NTP off, a time server failing, or before the first sync, with a time of 0 | The phone app has no working time server (Likely) |
| `e6` to `f2`, `03` | Normal running | Synced (Likely) |
| `00 01` | Generator 1 | Unknown, perhaps a local or PTP clock |
| `00 80` | Generator 2, whose clock was right | So `80` doesn't mean the time is wrong. Perhaps "not synced now" (Guess) |

- **Timestamps marked `7f 80` can't be used for latency.** Without a time server the phone app uses the
  device's own clock as it is. On the iPad that was 178 ms fast. (Confirmed)
- The second byte is not the online state (field 0a is) and not the NTP count. (Confirmed)
- The first byte drops over about 20 seconds after a start, then wanders by one or two steps. It
  was lowest with `time.google.com`. Perhaps a log-scale error estimate, with `7f` as "none".
  (Guess)
- Jack: the generators and the analyzer can sync by PTP or NTP. Which status value means which
  is unknown without knowing how each generator was set up.

### The cycle

- The iPad's 4-message cycle was 4000.2 to 4000.3 ms every time. The iPhones' were 3988.8 to
  4012.4 ms, differing by session for unknown reasons. Generator 1's was 4.000014 s, and generator
  2's 4.004 s, which is 240 frames of 59.94 Hz video. (Confirmed)
- The phone app syncs within about 4 seconds of starting and then holds within 1.5 ms of a steady
  pattern. Offline, the iPad drifted about 1.5 parts per million. (Confirmed)
- Changing the time server while the phone app runs can leave its clock off by tens of ms. Restart the phone app
  after changing it. (Likely)
- The phone app and the generator occasionally show the previous timestamp again, which looks like a
  delay 4 seconds too long. Filter those out.

### Measured delays

Medians, captured by QR Reader with a Mac webcam and microphone. "Embedded" is the time in the
code. Every Mac figure includes the Mac's clock offset from the phone, and the camera and
microphone paths.

| Device | Runs | Click minus embedded | QR seen minus embedded | QR seen minus click |
|---|---|---|---|---|
| iPad Pro 10.5 | 1, 413 sounds | -1.0 ms | 546 ms | 547 ms |
| iPhone 16 | 1, 13 sounds, hand held | +42 ms, rising | 576 ms | 532 ms |
| iPhone 16 Pro | 5, 11 to 19 sounds each | +57 to +72.5 ms | 537 to 564 ms | 484 to 497 ms |

Without audio, QR seen minus embedded ran 520 to 580 ms on every device, and 632 ms on the
iPhone 16 from only 8 readings.

**What these show:**

- **The embedded time is close to the first click of the sound, but how close depends on the
  model.** On the iPad it is the click, within a millisecond. On the iPhones the click comes
  40 to 70 ms later. (Confirmed for these three)
- **The click-to-QR gap doesn't follow field 04.** The iPhone 16 and 16 Pro have nearly the same
  field 04 but gaps about 40 ms apart. (Likely)
- **A phone's click offset moves by about 10 ms between runs**, from 72.5 to 57 ms on the 16 Pro
  within 20 minutes, while being steady within a run. (Confirmed)
- **The Macs hardly matter.** Two Macs recording the same phone at once heard every click 1.3 ms
  apart, steady to 0.1 ms. So their clocks, microphones and distances agree to about a
  millisecond. The MacBook Air's camera path was 13 ms faster than the main Mac's. Absolute
  camera delay can't be measured this way. (Confirmed)

### How to measure

- Use timestamps with status `xx 03` only, and leave out the first reading of a run, which may
  have been showing already. Camera frames are about 33 ms apart, so a single QR reading is only
  good to about that. Use medians.
- Click times are good to well under a millisecond.
- QR seen minus click is independent of the phone's clock, and is the cleanest comparison
  between phones.
- Use a stand: a hand-held phone gives scattered camera times and may trigger the tilt warning.
- To separate two Macs, record the same phone with both at once and compare the same codes.
- To measure the video chain, film a phone directly and through the chain in one shot.

## 7. What to build: a generator and an analyzer

What follows is what the evidence supports. Where a choice rests on a Guess, it says so.

### Generator

A source that a commercial analyzer, or the analyzer below, can't tell from the phone app or a
commercial generator.

1. **Clock.** Take a time from NTP or PTP. Pick event times T on a steady 4 s grid. The phone app's
   grid isn't locked to the second, and the hardware runs at 4.004 s (240 frames of 59.94 Hz),
   so either is accepted by whatever reads it. (Likely)
2. **Event.** At T, start the click train, then the burst, exactly as in part 4. For a picture
   source, centre the grey fade on T.
3. **Codes.** Build the plain bytes as in part 3, scramble with `scramble()` from part 2 and a
   random seed, and show them as QR byte mode, error correction M (what the phone app uses). Show the
   four messages in turn, each for about a second, changing about 0.5 s after each event.
   Message 1 carries T in field 02.
4. **Identity.** Choose:
   - Phone-like (`GL`, 62 bytes, padded): a random 6-byte device ID kept for the install, field
     03 with a model name, OS version, `12 10`, `ff ff` and a release week and year, and fields
     04, 05, 06, 09 and 0a. Copy 04, 05 and 09 from a real model in part 3, as their meaning is
     unknown.
   - Generator-like (`MB`, ending in one `00`): the unit's network address as the ID, field 03
     with the generator's model text (`kGeneratorModel` in `qr.hpp`), firmware and serial, field 04 all zero apart from `ff`, 09 `e1 00 00 00 00`,
     0a `01`, field 07 announcing the next T a second early, and the counter 0b.
5. **Status.** `xx 03` when synced (the phone app uses about `ea` to `f2`; `eb` is typical), `7f 80`
   with a time of 0 before the first sync. Never mark an unsynced clock `03`.

### Analyzer

1. **Decode** every QR code with part 2. Reject anything whose fields or padding don't check.
   Keep codes by position if two sources are in shot.
2. **Event time.** Take T from field 02 when its status ends `03`. Ignore `7f 80` (the device's
   unsynced clock) and zero times. Each code is good for one T; a repeat of the previous T is
   the phone app showing an old code.
3. **Lip sync.** Measure the fade centre in the picture (fit the 134 ms Hann pulse) and the
   first click in the sound (2 kHz high-pass, 0.5 ms envelope, onset at 50%, then check for the
   other 6 clicks at 25 ms). Click minus fade centre is the audio-video offset of the whole
   chain. Use the decoded T to pair the right fade with the right click, even when they are a
   second or more apart.
4. **Absolute delay.** With the analyzer's own clock on NTP or PTP, picture delay is fade centre
   minus T, and sound delay is first click minus T. This is the main reason the time is in the
   code.
5. **Per-model correction.** Each phone model plays its click a different amount after T
   (-1 ms to +72 ms measured, part 6), so a receiver needs a correction per model. Field 04 is
   the obvious candidate, as a number of microseconds, but it doesn't yet match the
   measurements. Until it's decoded, use a table of measured offsets by model string from field
   03, and show the raw field 04 alongside. (Guess that field 04 is the correction)
6. **Status to show**: model, OS and app version from field 03, network from 0a, sync status,
   tilt warnings, and the device ID so two phones can be told apart.

The commercial analyzer is the reference. Nothing here was tested against it.

## 8. How the data was captured

All captures were made with QR Reader, a Mac app written for this research, pointing a Mac
webcam at the device's screen, and for audio runs a Mac microphone. This part explains what
the logs held, so the figures in parts 6 and 11 can be judged.

### Log format

One tab-separated text file per recording. Times are UTC from the Mac's clock, with
microseconds.

| Column 2 | Line |
|---|---|
| `-`, `left`, `right`, `top`, `bottom` | A QR code. Column 3 is `hex:` and the raw payload (or the text, for text codes). For a `GL` code with a nonzero time, column 4 is the embedded time and column 5 the delay in ms. Column 6 is `late` if the code may have been showing before it was first read. The position tells two screens in one picture apart, and is `-` until two codes are seen together |
| `note` | A note Jack typed during recording, in column 3. It has the time it was saved, not when he started typing |
| `audio` | A WAV recording starting, or sound lost |
| `sound` | One phone app sound, see below |

- **A QR line's time is when the camera captured the frame**, from the frame's own timestamp,
  not when decoding finished. Each code is logged once, at the first frame it was read in, so
  its time is up to one frame (about 33 ms) after it appeared.
- **A sound line's time is the first of the phone app's 7 clicks**, on the same Mac clock.

Sound line columns:

| Column | Contents |
|---|---|
| 3 | The same moment, in seconds from the start of the WAV |
| 4 | How many of the 7 clicks were heard. Lines under 6 are mostly false sounds |
| 5-7 | Each click's time after the first in ms, its level in dB, and its strongest frequency in Hz (rough) |
| 8 | The tone burst's level above the room, in dB |
| 9 | How many of the burst's 96 tones are the usual ones |
| 10 | The burst: 32 groups of three tones in Hz |
| 11 | First click minus the nearest embedded time, in ms, for each position |

Older logs differ. The first three, from 12 December, have no position or delay columns. Audio
runs before 15 December 03:15 UTC have their sounds in separate `... audio.txt` files, with the
time in the first column.

### Things to know when reading the logs

- Logs from before 14 December show zero timestamps as 1970 with a huge delay in columns 4 and 5.
- Four codes in the first two logs were saved as garbled text and can't be recovered.
- Generator codes (`MB`) were logged as hex without a time.
- The phone app sometimes repeats the previous timestamp, which shows as a delay about 4 s too long.

## 9. Open questions and next tests

| Question | Test that would answer it |
|---|---|
| What field 04 means | iPhone 16 on a stand with audio, to check whether click offset plus field 04 is near 100 ms. More models. A different app version |
| Whether field 05's first bytes are size or ProMotion | An iPhone 15 Pro |
| What fields 06 and 09 and the header are | A different app version, or other platforms (Android, if the phone app exists there) |
| What the first status byte measures | The phone app with different time servers, and a deliberately bad one |
| What the generator status values mean | Generator captures with PTP, NTP and no sync, known for each |
| Why the iPhone cycle length and click offset vary by session | Repeated runs of one phone, noting restarts and temperature |
| How much of the 0.5 s QR delay is the Mac camera | Film a phone directly and through the video chain in one shot |

## 10. Data

**This document is meant to stand alone.** The raw logs, WAV recordings and screenshots stay with
Jack, and are available on request. Everything needed to build and check a decoder, generator or
analyzer is here: the algorithm, sample codes, the values for every device seen, the signal's
shape and the measured timing. File names in part 11 refer to Jack's logs.

What exists, if more is needed:

- QR logs from 12 to 15 December, about 3,600 decodable codes, from an iPhone 16 Pro, iPhone 17
  Pro, iPhone 16, iPad Pro 10.5 and two hardware generators (captured from recordings).
- WAV recordings of the phone app's sound from the iPad, iPhone 16 and iPhone 16 Pro runs.
- Jack's notes and the screen and webcam recordings behind part 4's fade, click and burst
  measurements. The QR section of those notes predates the descrambler and is out of date.

**Personal data.** The logs hold device IDs and network addresses, and Jack's screenshots hold
serial numbers. This document holds only the retired iPhone 16 Pro ID in the test codes, and
vendor prefixes. Keep it that way.

## 11. Evidence log

The tests in the order they were run. Times are UTC. Later tests sometimes revise earlier
readings, and parts 1 to 10 have the result.

### 11.1. First captures, 12 and 13 December

Logs in the parent `Documents` folder. "iPhone" is the iPhone 16 Pro. "Delay" is the Mac's
capture time minus the embedded time, leaving out the first reading of each run.

| File | Device | Clock status, in the order seen |
|---|---|---|
| QR Log Original | iPhone | `f1 03` and `f0 03`, alternating |
| QR Log 2 (NTP) | iPhone | `f1 03` throughout |
| QR Log No NTP | iPhone | `7f 80` throughout, with valid timestamps |
| iPad | iPad | `7f 80` with a zero timestamp, then `f2`, `f0`, `ef`, `ee`, `ec`, all with `03` |
| iPhone | iPhone | `eb 03` throughout |
| Both | iPad | `7f 80` with a zero timestamp, then `eb 03`, then `ea 03` |
| Both | iPhone | `7f 80` with a zero timestamp, then `eb 03` and `ec 03`, alternating |

| File | Device | Timestamps | Median delay | Range | Mean cycle |
|---|---|---|---|---|---|
| QR Log Original | iPhone | 24 | 562.9 ms | 534-580 | 4010.7 ms |
| QR Log 2 | iPhone | 35 | 560.5 ms | 539-579 | 3988.8 ms |
| QR Log No NTP | iPhone | 11 | 556.7 ms | 540-571 | 4012.3 ms |
| iPad | iPad | 30 | 539.9 ms | 521-551 | 4000.3 ms |
| iPhone | iPhone | 28 | 549.5 ms | 531-565 | 4012.4 ms |
| Both | iPad | 29 | 538.0 ms | 521-558 | 4000.3 ms |
| Both | iPhone | 29 | 552.2 ms | 535-570 | 4011.9 ms |

- **The cycle is not exactly 4 seconds, and the iPhone's varies by session.** It was
  about 4011-4012 ms in four runs and 3988.8 ms in one. The iPad's was 4000.3 ms in both.
- **The delay is not camera latency.** It also contains the gap between the phone
  taking the timestamp and showing the code, the webcam and decoding pipeline up to
  capture, and any difference between the phone's clock and the Mac's. The audio tests
  (11.12) later separated part of it.
- **The difference between two codes in one shot is more useful.** If both show the
  same source, the clock difference cancels and what remains is the extra path delay.
  Two separate phones do not cancel this way.

**Both.txt: the two phones drift through each other.**

Left is the iPad and right is the iPhone. (Confirmed)

- By embedded time, the iPhone starts 126.3 ms ahead and ends 198.6 ms behind. They
  are closest, 3.3 ms apart, at 22:21:36.752Z.
- By Mac capture time, which does not use the embedded values, the iPhone goes from
  133 ms ahead to 234 ms behind. This agrees within frame timing.
- The rate is 11.6 ms per cycle.

What this does and does not support:

- It shows the QR cycles crossed on screen.
- It contains **no fade times and no audio**. The fourth and fifth columns are the
  embedded timestamp and the delay. They are not a fade-center measurement.
- It follows that the click trains overlapped only if fades and clicks sit at the same
  offset from the timestamp on both phones. That is unproven here. The clicks have since been measured (11.3, 11.12).
- How long a crossing takes depends on each phone's cycle that day. At these rates, an
  iPhone starting 1 second ahead meets the iPad in about 6 minutes. Starting 1 second
  behind, it takes about 17. If the iPhone runs at 3988.8 ms, as in QR Log 2, the
  direction reverses.

### 11.2. Does the sound carry data?

**Nothing that changes from cycle to cycle, in the recordings so far.** This comes from
the two recordings behind the earlier notes, `phone_ref.mov` (screen recording) and
`Phone through camera.mov` (webcam), in `/Users/jackreynolds/Documents/ValidAnalyzer/media`.

- **The burst repeats exactly.** Lining up the four bursts in the screen recording gives a
  correlation of 0.9995 over the whole burst, and at least 0.999 in each of the 32 slots.
  So neither tones, levels nor phases change, and it can't contain the time. (Confirmed
  for this recording)
- **Both recordings have the same burst**, though they were made months apart. (Confirmed)
- **The clicks are evenly spaced** to about 0.03 ms in both, with the same level and pitch. (Confirmed)
- **The burst is structured like a code.** Each 25 ms slot has exactly three tones from a
  grid of 46, spaced 140.67 Hz from 800 to 7130 Hz. (Confirmed)

- **It doesn't identify the device.** The iPad plays the same burst (11.3), and
  `phone_ref.mov` is 1206 x 2622 pixels, an iPhone screen size. (Confirmed)

That leaves a fixed value. It is probably a constant pattern that lets the receiver
recognize the phone app. A license or an app setting hasn't been ruled out. (Likely)

The 32 slots, as three tone numbers each. Tone n is 800 + 140.67 n Hz:

    0/1/2     0/5/6     3/23/27   9/15/25   4/24/27   2/32/33   10/21/28  1/27/29
    1/31/33   5/42/44   4/15/20   10/38/43  2/28/29   2/36/37   13/34/44  4/31/36
    5/42/44   12/34/45  8/36/43   13/22/24  2/23/26   8/21/30   2/31/34   4/18/21
    6/10/11   6/41/44   6/23/30   3/33/37   4/40/43   3/25/29   8/20/27   1/19/21

Through a microphone a few tones are lost to echo and noise: 88 to 95 of 96 were found in the
webcam recording. A missing tone is only a real difference if the tone that replaced it
isn't left over from the slot before.

### 11.3. Wi-Fi test, iPad, 14 December

`Readouts/QR Log 2026-12-14 225709Z.txt` with its WAV and sound list: 28 minutes of the iPad
alone, 22:57:45 to 23:25:46 UTC (17:57 to 18:25 local). Jack turned Wi-Fi off after 10
minutes and on again 10 minutes later, without restarting the app. All 1,678 codes decode,
and no audio was lost.

**Field 0a shows whether the iPad is online.** It was `02` until Wi-Fi went off, `80` from
23:07:34 to 23:17:30, then `02` again. It is sent every 4 seconds, so it reacts within about
that. Nothing else in the codes changed. (Confirmed for this run)

**The clock status bytes don't react.** They went `7f 80`, `f0`, `ed`, `ec`, `eb` in the first
16 seconds, then stayed `eb 03` to the end, Wi-Fi or not.

**The embedded time is the moment of the first click.** The Mac heard the first click within
about 5 ms of the embedded time in nearly every cycle. The QR code with that time appears about
0.55 s later. The two clocks and the microphone's delay are only known to several ms, so the
small remainder means little. (Confirmed on the iPad)

**The iPad kept good time offline.** Typical first click minus embedded time:

| Period | Change |
|---|---|
| Wi-Fi off, 10 minutes | -0.8 to -1.6 ms, about 1.5 parts per million |
| First minute after Wi-Fi returned | -1.6 to about +1.5 ms |
| Next 7 minutes | on to +4.6 ms |

So the app appears to sync again when the network returns and adjusts gradually. The Mac's
own clock corrections are in these figures too, so treat them as approximate. (Likely)

**The burst is the same as in both earlier recordings**, before, during and after the Wi-Fi
gap. The app typically counted 90 of 96 usual tones. In the average of all the bursts, the six
missing ones were each outranked by an echo of the slot before, and were still there at least
15 dB above the background. (Confirmed)

The sound list (`... audio.txt`) was written by the first version of the audio feature. Its columns
are: UTC time of the first click, the same moment in WAV seconds, clicks heard out of 7, each
click's time in ms, level in dB and rough frequency in Hz, burst level above the room in dB,
usual tones out of 96, the tones in Hz, and first click minus embedded time in ms. Lines with
fewer than 7 clicks are mostly false sounds.

### 11.4. Settings test, iPad, 14 December

Three recordings in `Readouts`, with notes: `233513Z` (volume down), `233718Z` (volume off) and
`233946Z` (the rest). Times are UTC. The notes in them may have the time Space was pressed, as the
app was changed to use the saving time during the test.

| Change | Effect on the codes |
|---|---|
| Volume down, off and maximum | None |
| Brightness maximum | None |
| Line 1 text to `TEST1`, line 2 text to `LINE2` | None, so the text is not in the QR code |
| NTP server from automatic to `time.google.com` | Clock status and timestamp both changed |

Fields 03, 04, 05, 06, 09 and 0a, the device ID and the header never changed. (Confirmed)

**With the manual server, the phone app fell back to a different clock.** Jack saw a warning on its
screen that NTP was no good. Between 23:43:57 and 23:44:05:

- The status bytes went from `ec 03` to `7f 80` and stayed there until the recording ended a
  minute later. Field 0a stayed `02`, so the iPad was still online. (Confirmed)
- The embedded time jumped **178 ms ahead** of its 4-second pattern, while the codes kept
  appearing on screen at the same rhythm. The measured delay fell from about 550 to about 370 ms.
  (Confirmed)
- The likely reason is that the phone app normally corrects the iPad's clock with its own NTP result,
  and without one uses the iPad's clock as it is, which was about 178 ms fast. (Likely)

**So timestamps marked `7f 80` can't be trusted for latency.** The delay may look plausible and
still be wrong by however far the device's own clock is off. The iPhone's delays in QR Log No
NTP looked normal, which would mean its own clock happened to be close.

**Why it failed:** an iOS permissions problem on the iPad, not the server. The same server
synced normally on 15 December (11.7). (Jack, 15 December)

**Switching back to automatic** (`Readouts/QR Log 2026-12-14 235128Z.txt`, 23:51:28 to 23:53:19):

- The recording began with the manual setting still on, but the status was `e6 03` and the
  timestamps were normal. So the clock only failed when the setting was changed, probably
  because the app kept its last sync until then. (Likely)
- One code during the change, at 23:52:35, was `7f 80` and 182 ms ahead, like before.
- From the next code, at 23:52:39, the status was `ed 03` and the timestamp was back on its
  usual pattern. So the 178 ms jump reverses as soon as NTP works again. (Confirmed)
- Over the last 40 seconds the status went to `ee 03` and the timestamps moved about 27 ms ahead,
  in uneven steps, while the codes kept appearing on screen at the same rhythm. The app seems
  to be adjusting its clock after the new sync. Where it settles is unknown, because the
  recording ended. (Likely)

### 11.5. Restart test, iPad, 14 December

`Readouts/QR Log 2026-12-14 235448Z.txt`: the phone app restarted with NTP on automatic while the Mac
was recording, then left alone. The first code appeared at 23:55:01 and the recording ran to
00:00:21 UTC, 80 timestamps in all.

- **The phone app synced within about 4 seconds.** The first timestamp code, at 23:55:01, was zero with
  `7f 80`. The next, at 23:55:05, already had a normal time and `ea 03`. (Confirmed)
- **There was no settling period.** For the whole 5 minutes every timestamp sat within 1.5 ms
  of a steady 4.000217-second pattern, and within 3.2 ms at the very end. (Confirmed)
- The delay ran 538 to 567 ms, the same as other runs. Its sawtooth is the Mac camera's 33 ms
  frame spacing.
- The first status byte rose slowly: `ea` from the start, `eb` at 23:58:09 and `ec` at 00:00:17.
  Its meaning is still unknown.
- One timestamp was shown twice (23:56:56), as in earlier runs. No other field changed.

So the 27 ms creep after switching back to automatic in 11.4 was not part of a normal
start. It seems to come from changing the setting while the phone app is running. Restarting the phone app after
changing the NTP setting avoids it. (Likely)

### 11.6. The phone app's settings screen, 14 December

Screenshots in `Readouts`. iPad: `IMG_0001.PNG` (the main screen) and `IMG_0002`/`IMG_0003`
(Settings). iPhone: `IMG_8964.PNG` (the main screen) and `IMG_8965.PNG` (part of Settings).

**Version 1.2.16, build 202611121303.** Field 03 contains `12 10` on both devices, which fits
1.2.16 as `0x12` for 1.2 and `0x10` for 16. Both devices run 1.2.16, so this can't be confirmed
until a device runs another version. (Likely)

**Both main screens show "Net:" with the Wi-Fi symbol and "NTP: 3/5".** "Net:" probably matches
field 0a (online). (Likely) The NTP count is not the second status byte (11.7).

**Settings:**

| Setting | iPad | iPhone | Tested |
|---|---|---|---|
| Text line 1: show text, text, color, size | On, `TEST1`, Black, Large | Not shown (screen shows the default text) | Text only, no effect |
| Text line 2: show text, text, color, size | On, `LINE2`, Black, Very Large | Not shown (screen shows the default text) | Text only, no effect |
| Show Orientation Icon instead of QR code | **On** | **Off** | No |
| Give Haptic Feedback | On | On | No |
| Use Specific Time Server, and the server | Off, `time.google.com` | Off, `time.google.com` | Yes, 11.4 |

The orientation icon setting and the speaker icon (muted on the iPad) differ between the
devices. Neither turned out to affect the codes (11.4, 11.7).

### 11.7. Rotation and settings test, iPad, 15 December

`Readouts/QR Log 2026-12-15 000615Z.txt`, 00:06:27 to about 00:12 UTC. The orientation icon was
off for the run. The notes mark the end of rotating the iPad (00:08:16), haptics off
(00:08:26), both text lines off (00:09:27), "NTP 3/5" on screen (00:11:09), and the NTP server
set to manual with 4/5 on screen (00:11:46).

- **Fields 03, 04, 05, 06, 09 and 0a never changed**, through rotation, haptics and text. So
  they don't carry the device's angle or these settings. They also kept the values seen when
  the orientation icon was on, so that setting isn't in them either. (Confirmed, assuming the
  icon was on in the earlier runs, as in the screenshot)
- **The second status byte isn't the NTP count.** It stayed `03` while the screen showed 3/5 and
  then 4/5. (Confirmed)
- **A manual server worked this time, with `time.google.com`**, the same one that failed in
  11.4. One code at 00:11:39 was `7f 80` with its time 44 ms
  behind the usual pattern. Four seconds later the status was `e6 03`, then `e7 03`, and the
  timestamps were back on the pattern. (Confirmed) The first byte was lower than with automatic
  servers (`eb` or `ec`), so it may reflect the server's quality. Google's
  servers are stratum 1. (Unknown)
- After the restart at the start, the first byte went `f2`, `ef`, `ed`, `ec` in 20 seconds, then
  moved between `eb` and `ec`.

Fields 04, 05, 06 and 09 now look like fixed values for each device, or for the app. They
haven't changed in any test.

### 11.8. A second look at the unknown bytes, 15 December

Every value from both devices was tried as unsigned and signed bytes, 16- and 32-bit numbers in
both byte orders, half and single floats, BCD and bit patterns. They were also compared with
checksums and hashes of everything the devices are known to have. Data: 2,056 distinct codes
from all logs.

| Bytes | iPhone | iPad | Best reading |
|---|---|---|---|
| Plain 0-2 | `01 00 0c` | same | Unknown. Not a field: field lengths count themselves, and `00 0c` would overlap |
| Device ID | looks random | looks random | Later shown to be made at install (11.12) |
| 03 end | `ff ff 26 18` | `ff ff 18 11` | `ff ff` looks like "not set". Then the week and year the model went on sale |
| 04 | `02` `6b 78 00 00` `07 00` | `02` `65 8b 01 00` `07 00` | 2, then 30,827 and 101,221 (32-bit little-endian), then 7 |
| 05 | `6d ed 1e 32 55` | `03 04 1e 32 46` | Shared 30 and 50. Last byte 85 and 70 |
| 06 | `17 00 4c 04 17 00 b0 04` | same | Two pairs of 16-bit numbers: (23, 1100) and (23, 1200) |
| 09 | `dd ab a9 00 00` | `dd 58 a9 00 00` | Only the second byte differs |

**What holds up:**

- **Fields 04, 05, 06 and 09 are fixed.** None changed in any recording, over several days
  for the iPhone, through restarts, Wi-Fi loss, rotation and every setting tried. (Confirmed)
- **Field 06 reads cleanly as (23, 1100) and (23, 1200)**, the only field with round numbers.
  It's the same on both devices, so it is probably an app constant. (Likely)
- **The scrambler seed is random.** All 256 values occur, each bit is set about half the time,
  and it has nothing to do with the timestamp. (Confirmed)
- **The timestamp is integer nanoseconds**, not a converted floating-point number, which would
  only give steps of about 240 ns at today's date. Every last digit occurs. (Confirmed)
- **The last two bytes of field 03 are probably the model's release week and year.** The
  iPhone 16 Pro went on sale on 20 September 2024, ISO week 38 of 2024: bytes 38 and 24. The
  iPad Pro 10.5-inch went on sale on 13 June 2017, ISO week 24 of 2017: bytes 24 and 17. Both
  numbers match on both devices. They can't come from the device itself, so the phone app probably has
  a table of models. (Likely) A third model would confirm it.
- If the phone app has a table of models, the other per-device fields (04, 05 and 09) may come from it
  too, perhaps as calibration values. None matched the known model specifications: memory
  (8 and 4 GB), processor cores (6 and 6), screen scale (3 and 2), pixels per inch (460 and 264),
  screen size in pixels or points, or refresh rate (120 Hz on both). (Unknown)

**Ruled out:**

- **No checksum or hash** matches any unknown bytes on both devices. Tried: CRC-8 (4 kinds),
  CRC-16 (8 kinds, including the scrambler's own polynomial), CRC-32 and CRC-32C, Adler-32,
  FNV-1a, MD5, SHA-1, SHA-256, sums and XOR. Inputs: model, OS version, device ID, header, each
  field, the app version and the build number. About 8,400 combinations, no hit of 2 or more
  bytes, and one 1-byte match, about what chance gives. The payload has no checksum: the
  field lengths and zero padding already account for every byte.
- **Floats** give nothing sensible in any field.
- **Free storage, uptime, battery, volume, brightness, angle and the settings** can't be the
  per-device values, because those all change and the fields don't.
- **The 4-second cycle doesn't count audio buffers.** Cycle-to-cycle times vary smoothly, with
  no jumps of a buffer's length. Why the iPhone's cycle differs by session is still unknown.

**What an iOS app can read without asking.** No permission prompt is needed for the model
identifier (`iPhone17,1`), the OS version, the vendor ID (a random ID shared by one maker's apps on
a device), screen size and scale, memory, processor count, storage, uptime, locale, time zone,
battery and audio settings. The serial number, IMEI, network addresses and the user's device name
are not available to apps. So the device ID can't come from the serial number, and a hash of the
vendor ID is the likeliest source, which can't be checked from outside the app.

**Device properties (screenshots `iPhone SN1`, `iPhone SN2` and `iPad SN` in `Readouts`).**
Serial numbers, Wi-Fi and Bluetooth addresses, model numbers, IMEIs, EID and ICCID were run
through the same checksums and hashes, as text, lower case, UTF-16, and the serial numbers as
base-34 and base-36 numbers. About 4,500 combinations: no match of 3 or more bytes on either
device, and none of 2 or more on both. The device ID is not derived from any of them in these
ways. (Confirmed for these methods)

One coincidence: the iPhone's field 04 holds 30,827, and its free storage was 30.8 GB. The iPad's
holds 101,221, though it has only 64 GB, with 27.91 GB free. The iPhone's value was also the same
on 12 and 14 December, while free space normally changes. So it's probably chance. Changing the
iPhone's free space by a gigabyte or more and recording again would settle it. (Unknown)

With two devices that never change, these fields can't be decoded further from captures. A
third device, or another app version, is the only way to get more out of them.

### 11.9. The hardware generator, 15 December

The first generator readout: 28 codes captured from the commercial generator's video signal,
01:23:24 to 01:23:50 UTC. The Mac app doesn't decode them, because it only accepts `GL` codes,
so they are logged without a time.

**Same format as the phone app.** (Confirmed)

- The codes start `MB` instead of `GL`, then a random seed byte.
- The scrambler is identical. Every code descrambles cleanly with the same constants.
- The header starts `01 00 0c`, like the phone app, then a 6-byte device ID.
- Fields have the same type, length and data layout.

**Differences in the container.** The codes are 43, 46 or 55 bytes, not always 62, and end
with one `00` after the last field instead of padding. (Confirmed)

**Messages.** A cycle of four, about one second each, repeating every 4 seconds:

| Slot | Phone app | Generator |
|---|---|---|
| 1 | 02, 03 | 05, 08, 02, 0b |
| 2 | 09, 0a | 03, 04, 09, 0a |
| 3 | 06 | 03, 04, 09, 0a (repeated) |
| 4 | 04, 05 | 05, 08, 07 |

**Fields compared:**

| Field | Phone app (iPhone / iPad) | Generator | What it suggests |
|---|---|---|---|
| Device ID | looks random | starts `54 10 ec`, the prefix registered to Microchip Technology | A network hardware address. The iOS app can't read one, so it probably makes its own |
| 02 | time + `eb 03` etc. | time + `00 01` | Same time format. Status differs, see below |
| 03 model | `iPhone17,1`, `iPad7,3` | the generator's own name | Confirmed: the model text |
| 03 version | iOS version | `01 0b 01`, read as 1.11.1 | Firmware or operating system version (Likely) |
| 03 next 2 | `12 10` (1.2.16) | `1b 08` (1.11.8) | Software version, `0x12` and `0x1b` read as 1.2 and 1.11 (Likely) |
| 03 next 2 | `ff ff` | `df 0c`, 3,295 | `ff ff` means none. Perhaps a serial or revision (Guess) |
| 03 last 2 | 38, 24 and 24, 17 | 9, 20 | Week and year: model release, or for hardware its manufacture date (Likely) |
| 04 | `02` + number + `07 00` | `00 00 00 00 00 ff 00` | First byte may be the platform, 02 for iOS (Guess) |
| 05 | `6d ed 1e 32 55` / `03 04 1e 32 46` | `09 10 06 23 13` | Unknown |
| 06 | 23, 1100, 23, 1200 | not sent | Specific to the app (Likely) |
| 07 | not sent | a time, with `00 01` | The same time as the next field 02, sent about a second earlier |
| 08 | not sent | `01` + an 8-byte address with the same Microchip prefix and `ff fe` in the middle | A network address in IPv6 interface-ID form (Likely) |
| 09 | `dd ab a9 00 00` / `dd 58 a9 00 00` | `e1 00 00 00 00` | Unknown |
| 0a | `02`, `80` offline | `01` | Network type: `01` wired, `02` Wi-Fi (Likely) |
| 0b | not sent | 1, 2, 3 ... 7, one higher every cycle | A counter (Confirmed for this run) |

**The generator's clock.** Its timestamps say 11 May 2024, about 17:38 UTC, 947 days before the
capture. Probably the date of the recording Jack captured from, as with generator 2 (11.10). Its
status is `00 01`, unlike any phone app value. (Unknown)

**Timing within the generator is steady.** Its timestamps step by 4.0000135 s, and the gap
between its clock and the Mac's stayed within a few ms over the run. A field 07 time always
matches the field 02 time a second later, within 5 microseconds. So the generator may announce
the moment of the next sync event in advance, then confirm it. (Guess)

**What it changes for the phone app.**

- Field 0a probably names the network type, not just online or offline.
- The device field is a model, a version, a software version, a number and a date code. The
  generator's date code is probably when it was made, and the iPhone's and iPad's are when
  their models came out.
- Field 06 belongs only to the app, so it is probably an app setting or a value for the screen.
- Per-model calibration must be carried in the code, since receivers can't depend on a server to
  know new models (Jack). The generator's field 04 is zero where the phones have 30,827 and
  101,221, as microseconds 30.8 ms and 101.2 ms. That fits a delay the receiver subtracts, and
  a hardware generator that needs none. (Guess)

### 11.10. A second generator, 15 December

`Readouts/Generator 2.txt`: 112 codes from a recording of another TV truck's commercial generator,
captured by the Mac 01:49:37 to 01:51:34 UTC. All decode with the same scrambler.

**Its timestamps are from 21 November 2026, about 21:44 UTC**, 23 days before the capture. Jack
confirmed the recording was made then, about 4:44 PM EST, so this generator's clock was correct
while its status read `00 80`. (Confirmed) The first generator's
timestamps, 11 May 2024 about 17:38 UTC, may also be a real recording date rather than an unset
clock. (Likely if both were recordings)

**Same as the first generator:**

- The model text, the `01 0b 01` version and the date code, week 9 of 2020.
- Field 04 (`00 00 00 00 00 ff 00`), field 09 (`e1 00 00 00 00`) and field 0a (`01`).
- First status byte `00`.
- Field 07 carries the same time as the next field 02, a second earlier.
- The device ID is again a network hardware address, from another Microchip Technology
  prefix. So on hardware the device ID is the network address. (Confirmed for both)

**Different:**

| | Generator 1 | Generator 2 | Reading |
|---|---|---|---|
| 03, software version | `1b 08` (1.11.8) | `1d 02` (1.13.2) | Different firmware (Likely) |
| 03, next 2 bytes | 3,295 | 4,123 | Unit serial number. The phone app sends `ff ff` (Likely) |
| 05, last byte | `13` | `14` | Rest is `09 10 06 23`. Perhaps a hardware revision (Guess) |
| 08 | network address | not sent | |
| 0c | not sent | `16 23` | New field, unknown |
| 0b | 1, 2, ... 7 | 0 to 5, then repeats | A counter. Its cycle differs, unknown why |
| Status, second byte | `01` | `80` | See part 6 |
| Cycle | 4.000014 s | 4.004020 s | 4.004 s is 240 frames of 59.94 Hz video. The generator seems to run on video timing (Likely) |

**What it changes.**

- The date code is per model. Both units have the same one, so for the phones too it's the
  model's date, from the phone app's own table. (Likely)
- Fields 04 and 09 are per model, not per unit. That fits Jack's point that model calibration
  travels in the code. (Likely)
- `80` in the second status byte came with a correct date here, so it doesn't mean the time is
  invalid. That rules out my earlier "second byte is the source" reading as stated.

### 11.11. iPhone 17 Pro and iPhone 16, 15 December

`Readouts/iPhone 17 Pro.txt` (02:18:30 to 02:20:14 UTC, the phone app showing NTP 4/5) and
`Readouts/iPhone 16.txt` (02:27:16 to 02:27:54 UTC, NTP 3/5). One device each. All codes decode.

| | iPhone 16 Pro | iPhone 17 Pro | iPhone 16 | iPad Pro 10.5 |
|---|---|---|---|---|
| Model text | `iPhone17,1` | `iPhone18,1` | `iPhone17,3` | `iPad7,3` |
| OS | 27.2.1 | 27.2.0 | 26.4.2 | 17.7.11 |
| App version | 1.2.16 | 1.2.16 | 1.2.16 | 1.2.16 |
| Date code | wk 38, 2024 | wk 38, 2025 | wk 38, 2024 | wk 24, 2017 |
| Went on sale | 20 Sep 2024 | 19 Sep 2025 | 20 Sep 2024 | 13 Jun 2017 |
| 04 number | 30,827 | 30,318 | 33,981 | 101,221 |
| 05 | `6d ed 1e 32 55` | `6d ed 1e 32 55` | `71 f5 1e 32 55` | `03 04 1e 32 46` |
| 06 | same | same | same | same |
| 09 | `dd ab a9 00 00` | `dd 04 b3 00 00` | `dd ff b8 00 00` | `dd 58 a9 00 00` |
| Status | `eb`/`ec 03` | `eb 03` | `ed 03` | `ea`-`f2 03` |
| Median delay | 550-563 ms | 558 ms | 632 ms (8 readings) | 538-540 ms |
| Cycle | 4011-4012 or 3988.8 ms | 4009.3 ms | 3993.0 ms | 4000.2 ms |

**The date code is the model's release week.** Four phone models and both generators fit,
including two new ones. (Confirmed)

**Field 05 follows the screen.** The 16 Pro and 17 Pro have the same 6.3-inch, 2622 x 1206
screen, and identical field 05. The iPhone 16's screen is slightly smaller, and its 05 differs
only in the first two bytes. The last byte is 85 on all three iPhones and 70 on the iPad. The
exact encoding is unknown. (Likely)

Display traits tested against field 05 (Jack asked about ProMotion):

| | 16 Pro | 17 Pro | 16 | iPad Pro 10.5 |
|---|---|---|---|---|
| Field 05 | `6d ed 1e 32 55` | `6d ed 1e 32 55` | `71 f5 1e 32 55` | `03 04 1e 32 46` |
| Screen type | OLED | OLED | OLED | LCD |
| ProMotion | yes, 1-120 Hz | yes, 1-120 Hz | no, 60 Hz | yes, 24-120 Hz |
| Size | 6.3 in | 6.3 in | 6.1 in | 10.5 in |
| Pixels per inch | 460 | 460 | 460 | 264 |
| Peak brightness | 2000 nits | 3000 nits | 2000 nits | 600 nits |

- **The last byte follows the screen type**: 85 on all three OLED iPhones, 70 on the LCD iPad.
  It can't be ProMotion, since the iPhone 16 lacks it but has 85. (Likely)
- **The first two bytes could be ProMotion or size.** They match on the two Pros and differ
  on the iPhone 16, and both traits split the phones the same way. The iPad has ProMotion but very
  different bytes, so if it's ProMotion it's a number, such as a refresh range or timing, not a
  yes/no flag. (Unknown)
- **Not brightness or pixel density.** The 16 Pro and 17 Pro differ in brightness but match, and
  the iPhone 16 has the same density as the Pros but differs.
- An iPhone 15 Pro would separate the two: it has the iPhone 16's 6.1-inch screen, but with
  ProMotion. A plain iPhone 17 wouldn't help, as it matches the 17 Pro on both.

**Fields 04 and 09 differ even between the 16 Pro and 17 Pro**, so they aren't only about the
screen. They may describe audio or processing. As microseconds, 04 is 30.8, 30.3, 34.0 and
101.2 ms. It doesn't line up with the measured delays: the iPad has the largest 04 but the
smallest delay. (Unknown)

**The NTP count isn't in the codes.** The 17 Pro (4/5) and the 16 (3/5) both had `03` as the
second status byte, and the first byte differed in the opposite direction from a count.
(Confirmed)

**The device IDs look random again**, with no network-address pattern. (Confirmed)

**An odd extra code.** Both recordings contain a few codes (4 and 1) with an all-`ff` device ID
and only field 04, holding 38,200, caught in single frames in place of the phone's own code. They
aren't misreads, which can't pass the padding check. Jack held both phones by hand.

**Confirmed: it's the tilt warning.** Jack captured the code the phone app shows when the device is tilted
too far (`Readouts/TILT WARNING.txt`, 02:33:46 UTC). It is the same code exactly: device ID all
`ff`, and only field 04, `02 38 95 00 00 07 00` (38,200). So it carries no device identity and no
timestamp, and a receiver can tell the image isn't usable. (Confirmed) Since it fills the same
field 04 as the phones' own values, with the same `02` start and `07 00` end, field 04 probably
has the same meaning in both, with 38,200 as a default. (Guess)

**The iPhone 16's delay was about 70 ms longer** than the other phones, though from only 8
readings. A longer run would show whether that's real.

### 11.12. Audio timing tests, 15 December

The QR log `Readouts/iPhone 16 with audio 4.txt` (02:57:15 to 03:00:01 UTC) and its three sound
lists, renamed `... audio 1.txt` to `... audio 3.txt`. Audio was started three times, so there
are three lists. Only one has usable sound: 13 phone app sounds with all 7 clicks, from 02:58:42 to
02:59:58. The other two only caught a few faint, partial sounds.

| | iPhone 16 (13 sounds) | iPad Pro 10.5 (413 sounds, 14 December) |
|---|---|---|
| Field 04 | 33,981 (34.0 ms) | 101,221 (101.2 ms) |
| Click minus embedded time | +42 ms, rising from 35 to 45 | -1.0 ms |
| QR seen minus embedded time | 576 ms | 546 ms |
| QR seen minus click | 532 ms | 547 ms |

**What it shows:**

- **Field 04 doesn't match the click-to-QR gap.** If it were a delay the receiver should allow
  for, the iPad's gap should be about 67 ms longer than the iPhone 16's. It's 15 ms longer.
  (Likely, from one short run)
- **The iPhone 16's click comes about 40 ms after its embedded time, while the iPad's is on it.**
  So the embedded time is not always when the click is heard. That 40 ms isn't field 04's
  34 ms either, as the iPad would then be 101 ms late. (Likely)
- The iPhone's click moved 10 ms later over one minute, while its status went from `ed` to `ef`.
  The phone app was probably still settling its clock after a start. (Guess)
- The iPhone 16's camera times vary more than the iPad's, probably because the phone was hand
  held. Each value is a median, so a few late reads don't change it.

**Caveats.** It's one short run against an iPad recorded a day earlier, maybe with the
microphone somewhere else. Moving the microphone 34 cm adds only 1 ms, so that matters little.
A run of each phone for a few minutes on a stand, one after the other, would settle it.

**iPhone 16 Pro with audio** (`Readouts/QR Log 2026-12-15 032145Z.txt` and its `audio.txt`,
03:21:56 to 03:23:34 UTC, the phone app restarted at about 03:22:55). 18 clean sounds, on a steady
level.

| | iPhone 16 Pro | iPhone 16 | iPad Pro 10.5 |
|---|---|---|---|
| Field 04 | 30.8 ms | 34.0 ms | 101.2 ms |
| Click minus embedded time | +70 ms (66 to 73) | +42 ms | -1 ms |
| QR seen minus embedded time | 560 ms | 576 ms | 546 ms |
| QR seen minus click | 491 ms | 532 ms | 547 ms |

- **The click-to-QR gap still doesn't follow field 04.** The 16 Pro and 16 have nearly the
  same field 04, but gaps 41 ms apart. (Likely)
- **Each phone's click lands at its own offset from the embedded time**, steady within a few
  ms on the 16 Pro, before and after the restart. So the embedded time is not "when the sound
  plays" on every model. (Confirmed for these three)
- A curiosity: click offset plus field 04 is 101 ms on the 16 Pro and 100 ms on the iPad, but
  76 ms on the iPhone 16, whose run was short and still settling. If a repeat of the iPhone 16
  gives about 100 ms too, field 04 may be the part of a fixed 100 ms budget that the phone app leaves
  for the device's own audio output. (Guess)

**The device ID doesn't change on restart.** The 16 Pro's ID was the same before and after the
restart, and the same as on 12 and 14 December. Every other field was unchanged too.
(Confirmed)

**Reinstalling the phone app changes the device ID.** Jack reinstalled the phone app on the 16 Pro and recorded
again (`Readouts/QR Log 2026-12-15 032735Z.txt`, 03:27:40 UTC on, 11 sounds). The device ID was
new, while fields 03, 04, 05, 06 and 09 were unchanged. The click came 72.5 ms after the embedded
time (70 before), and the QR code 484 ms after the click (491 before). Click offset plus field 04
is 103 ms. So the device ID is stored by the app and made fresh when it's installed, probably
from a random value. It is not a hardware ID. (Confirmed)

**Same phone, a different Mac.** `Readouts/MacBook Air.txt`: the 16 Pro (same install as the
reinstall run) captured by a MacBook Air, 03:39:48 to 03:40:54 UTC, with the new app that puts
sound lines in the log. 15 clean sounds. This was the first live-microphone run of that version,
and it worked.

| Capture | Click minus embedded | QR seen minus embedded | QR seen minus click |
|---|---|---|---|
| Main Mac, 03:21 (before reinstall) | 70 ms | 560 ms | 491 ms |
| Main Mac, 03:27 (after reinstall) | 72.5 ms | 557 ms | 484 ms |
| MacBook Air, 03:40 | 67 ms | 564 ms | 490 ms |

- **The two Macs agree within about 6 ms**, despite different cameras, microphones and clocks.
  So the Mac side adds little to the differences between phones, and the iPhone 16 Pro's 70 ms
  click offset, against the iPad's -1 ms, comes from the phones. (Likely: the runs weren't at the
  same time, so this assumes the phone behaved the same in each)
- Click offset plus field 04 is 98 ms here, again near 100.
- A capture by both Macs at the same moment would split the Mac-side delays exactly, as the phone
  side would then be identical in both.

**Both Macs at once.** `Readouts/QR Log 2026-12-15 034407Z.txt` (A) and `... 034411Z.txt` (B)
are the two Macs recording the 16 Pro at the same time, 03:44:20 to about 03:45:40 UTC, with
audio. A is the MacBook Air and B the main Mac (Jack confirmed).
Every one of the 19 sounds and 19 timestamps was caught by both.

| | A | B | A minus B |
|---|---|---|---|
| Click minus embedded | 57.9 ms | 56.6 ms | +1.3 ms, within 0.1 ms on every click |
| QR seen minus embedded | 537 ms | 546 ms | -12 ms median, varying by about one camera frame |
| QR seen minus click | 484 ms | 497 ms | -13 ms |

- **The Macs' clocks and microphones agree to about 1 ms.** The same click is heard 1.3 ms
  apart, steady to a tenth of a ms. That covers the clock difference, the microphones' delays
  and the distance to each, together. (Confirmed)
- **The MacBook Air's camera path is about 13 ms faster than the main Mac's.** Each code is seen 12 to 13 ms earlier
  on A. Single readings vary by about a frame (33 ms), as expected. (Confirmed)
- **So between these two Macs, only the camera path differs, and by little.** Absolute camera
  delay can't be found this way, only the difference.
- **The phone moved, not the Macs.** Both Macs put the click 57 ms after the embedded time,
  against 67 to 72 ms in the runs 15 to 20 minutes earlier. So the 16 Pro's click offset varies
  by about 10 ms from run to run. Click offset plus field 04 is 88 ms here, so the 100 ms idea
  is weaker. (Likely)

**The iPhone 16's device ID changed.** This run's ID differs from the iPhone 16 recording 30
minutes earlier, while every other field is the same. Jack confirmed the phone app was
reinstalled on it between the two recordings, which gives a new ID (above). (Confirmed) The iPhone 16 Pro and the iPad kept
theirs across days and restarts, including a restart during a recording.
