# valid: Windows deployment guide (first hardware run)

Target: Windows 10 Pro, Blackmagic DeckLink IP HD Optical, ST 2110 with NMOS, routed from EVS Cerebrum.
Written 2026-12-20 against main 1b28725 (PR 51). **Nothing here has run on real hardware yet.** Section 9 lists what is unproven so you know what to watch.

## 1. What you need

**Hardware**
- PC with a free PCIe slot, x4 or wider (card is PCIe 4-lane Gen 2, low profile; fit the low-profile bracket if the case needs it).
- DeckLink IP HD Optical: one 10GBASE-LR SFP+ port (single-mode fibre, ships with the module). The switch port needs a matching LR optic and single-mode patch lead. Check that before leaving the bench.
- The card has **2 capture and 2 playback channels** over the one port, each carrying up to 16 audio channels. valid uses one input (and optionally one output for its generator).
- A PTP grandmaster reachable on the media VLAN, and the switch configured for multicast (IGMP).

**Software to install**
1. **Blackmagic Desktop Video 16.6** (64-bit Windows 10/11). Download from Blackmagic's support page. 16.6 matches the SDK headers valid was built with and fixes DeckLink IP network, NMOS and PTP issues, so use it and then **don't update it casually**. Write the version down: any driver change needs a recalibration (spec §8.1). Reboot after install.
2. **valid.exe** plus its folders (see section 3 for building it).
3. Nothing else for live work. ffmpeg, Python and the reference media are only for file input and tests.

## 1a. Your machine: Dell Precision T5810

Single-socket Xeon E5 v3/v4 (LGA2011-3), Intel C610/C612 chipset, 425 W or 685 W supply. Spec source: [Dell T5810 owner's manual](https://www.dell.com/support/manuals/en-us/precision-t5810-workstation/precision_t5810_om_pub/technical-specifications?guid=guid-cb1a5aa6-1e70-44b9-b690-59507a3a9f31&lang=en-us). Single socket means no NUMA concerns. The Xeon has no integrated graphics, so the box needs a video card for a console (put it in a x16 slot).

**Which slot for the DeckLink IP HD Optical.** The card is PCIe Gen 2 x4, low profile. The T5810 slots are:

| Slot | Electrical | Notes |
|---|---|---|
| SLOT1 | PCIe 3.0 x8 | **Best choice.** CPU-attached and wider than the card needs; the card runs at x4. |
| SLOT2 | PCIe 3.0 x16 | Usual video card slot. |
| SLOT3 | PCIe 2.0 x1 | Too narrow. Do not use. |
| SLOT4 | PCIe 3.0 x16 | Fine as a second choice if SLOT1 is taken. |
| SLOT5 | PCIe 2.0 x4 | Meets the card's x4 Gen 2 exactly but goes through the chipset, so it shares bandwidth with SATA, USB and the NIC. Avoid unless nothing else is free. |
| SLOT6 | legacy PCI | Not usable. |

Confirm slot numbers against the labels on your board and the manual. After installing, open Desktop Video Setup and check the card reports its full link (x4); Windows Device Manager > the card > Details > "PCI Express link width" is another check. Do not put it behind a riser or splitter. Make sure it has airflow, as the optic and card run warm. Use the low-profile bracket if the case needs it.

**BIOS (press F2 at the Dell logo).** First **update the BIOS** to Dell's latest T5810 release (Dell support site, using the service tag) before anything else. Then, per the [setup options reference](https://www.dell.com/support/manuals/en-us/precision-t5810-workstation/precision_t5810_om_pub/system-setup-options?guid=guid-b4842e5c-f56b-48e9-811c-9994145825fd&lang=en-us) (option names there; I could not check exact menu paths on the screen, so look under Performance, Power Management and Advanced):

| Option | Set to | Why |
|---|---|---|
| Performance > **C States** | **Disabled** | Deep CPU sleep adds wake-up jitter to the frame callbacks. valid timestamps from the card's clock, but jitter still hurts the QR/latency timing and can cost frames under load. If you want a gentler start, try disabled for the first run; it only costs power. |
| Performance > **Intel SpeedStep** | **Disabled** (optional) | Fixed clock speed. Windows' High performance plan does most of this anyway. |
| Performance > **Intel TurboBoost** | Leave Enabled | Gives headroom for the analysis burst when a tone first locks. Disable only if you want completely steady clocks. |
| Performance > **Hyper-Thread Control** | Leave Enabled | The analysis runs 16 channels in parallel. |
| Power Management > **AC Recovery** | **Power On** | The box comes back by itself after a power cut, and the Task Scheduler entry restarts valid. Default is Power Off. |
| Power Management > **Deep Sleep Control** | Disabled (default) | No S4/S5 power-down tricks. |
| Power Management > **Wake on LAN** | Disabled, unless you want it | Not needed. |
| Advanced/PCIe > **ASPM** (if shown) | **Disabled** | Link power saving can stall the card. The setup reference lists it as Auto by default. |
| PCIe LinkSpeed (if shown) | Auto | Leave default; no reason to force a speed. |
| Virtualization / VT for Direct I/O | Leave as is | Not used by valid. |
| Secure Boot | Leave as is | Works either way on a UEFI Windows install. The Blackmagic driver is signed. |
| Boot > Boot List Option | **UEFI** for a fresh Windows install; keep whatever the existing install uses | Don't switch an installed Windows between Legacy and UEFI or it will not boot. |

Windows side, this combines with section 2: High performance power plan and PCI Express Link State Power Management = Off.

## 2. Windows settings that must be done

| Setting | What to do | Why |
|---|---|---|
| Power plan | Control Panel > Power Options > High performance (or Ultimate). Never sleep, never turn off display-triggered sleep, hard disk never off. In the plan's advanced settings set **PCI Express > Link State Power Management = Off** and **USB selective suspend = Disabled**. | Sleep or PCIe link power saving drops the card mid-run. |
| Windows Update | Pro has gpedit: `gpedit.msc` > Computer Configuration > Administrative Templates > Windows Components > Windows Update > "Configure Automatic Updates" = notify/download only, and "No auto-restart with logged on users". Set active hours to cover the measurement window. Windows 10 is past end of support (Oct 2025) unless you have ESU, so keep this box off the open internet. | A forced restart mid-measurement. |
| Defender | Add exclusions for the folder holding `valid.exe`, the logs, and `C:\Program Files\Blackmagic Design`. | A scan that stalls disk I/O is the likeliest cause of dropped frames. |
| Firewall | Inbound allow, private/domain profile: **TCP 8080** (valid web UI, only if operators browse from other PCs). Desktop Video's NMOS node and mDNS must also be reachable: **UDP 5353** (mDNS/DNS-SD) and the NMOS HTTP port(s) the card advertises. Easiest: let the Desktop Video installer create its rules, then check them in Windows Defender Firewall > Inbound rules. Set the media NIC's network profile to Private or Domain, not Public. | Cerebrum cannot discover or route the card if mDNS or the NMOS ports are blocked. |
| Time | Leave the Windows Time service running. valid's QR timing wants an NTP source (`clock` in config); on a closed plant point it at an internal NTP server, or the system clock. | QR "Content/Latency" readings and clock quality (n/5). |
| Run mode | Task Scheduler at startup (section 6), "Run whether user is logged on or not", highest privileges. | Starts after power loss, restarts after crash. |
| Admin | Install Desktop Video and make firewall changes as an administrator; Desktop Video Setup needs admin to save network settings. | |

## 3. Get valid onto the box

**Option 0, the setup script (recommended).** Download the zip from the repository's Releases page (workflow `windows-release`), unzip it on the box, and from an administrator PowerShell in that folder:
```powershell
Set-ExecutionPolicy -Scope Process Bypass
.\setup-windows.ps1 -Token 'a-long-secret' -AllowFrom <container host IP> -WhatIf   # preview
.\setup-windows.ps1 -Token 'a-long-secret' -AllowFrom <container host IP>
```
It does steps 2 (power, update, Defender, firewall for TCP 8080, start-at-boot task) and the config in section 5, and checks Desktop Video is installed first. It does not touch the BIOS, the driver install, Desktop Video Setup, Cerebrum or calibration. `-Uninstall` reverses it. Run `Get-Help .\setup-windows.ps1 -Detailed` for options. Then continue at section 4. The manual options below do the same by hand.

**Option A, build on the box** (needs internet once):
1. Install Visual Studio 2022 Build Tools, workload "Desktop development with C++" (includes CMake) and Git.
2. In "Developer PowerShell for VS 2022":
```powershell
git clone https://github.com/jreynolds67/validanalyzer.git C:\src\validanalyzer
cd C:\src\validanalyzer
cmake -S cpp -B build\cpp -DCMAKE_BUILD_TYPE=Release
cmake --build build\cpp --config Release -j
```
The binary is `build\cpp\Release\valid.exe`. The DeckLink binding builds by default on Windows (the SDK headers are in the repo).

**Option B, build elsewhere and copy.** Same commands on any Windows PC with the tools, then copy `valid.exe` to the appliance. The release build uses the static C runtime, so it needs no Visual C++ redistributable.

Lay out the appliance:
```
C:\valid\valid.exe
C:\valid\docs\profiles\      (copy from the repo; the config points at it)
C:\valid\config\valid.json   (section 5)
C:\valid\logs\
C:\valid\calibration.json    (created in section 7)
```

## 4. Configure the card (Desktop Video Setup, not valid)

valid never speaks NMOS or PTP itself. It reads whatever arrives on the capture input. All of this is in **Blackmagic Desktop Video Setup**:
1. Open the card; set the management/media IP addresses for the SFP port (static is safest) and the PTP domain to match the grandmaster.
2. Confirm PTP shows locked.
3. Confirm the NMOS node is enabled and registers with your IS-04 registry (or is visible peer-to-peer by mDNS). The card advertises IS-04 v1.3.2 and IS-05 v1.1.2.
4. On the Cerebrum side, the card's receiver(s) and sender(s) should appear as NMOS resources. **Routing is done in Cerebrum** (IS-05 connect): route the source you want to measure to the card's **receiver 1**, so valid's capture sees it, and, if using the generator output, route the card's sender 1 where you want the test signal to go.
5. The stream must be **1080p59.94 with all 16 audio channels in one flow** (the VALID profile is 16 channels; fewer works since Dec 18, see section 8). Format other than the one in valid's config is shown as no input until it matches; change `mode` and restart for another format. Supported mode names: 1080p59.94, 1080p50, 1080p29.97, 1080p25, 1080p23.98, 1080p24, 720p59.94, 720p50.

Order of bring-up: power, driver, Desktop Video Setup shows the card, PTP locks, NMOS visible in Cerebrum, route a signal, then start valid.

## 5. valid configuration

Start from `config\valid.decklink-mock.example.json` and change the input/output to the real card. Minimal capture-only config (save as `C:\valid\config\valid.json`):

```json
{
  "input":  { "type": "decklink", "device": "0", "mode": "1080p59.94", "channels": 16 },
  "profile_dir": "../docs/profiles",
  "calibration": "../calibration.json",
  "log": { "stdout": false, "file": "../logs/valid.jsonl" },
  "clock": { "ntp_server": "<your NTP server>", "fallback_server": "", "interval_s": 64 },
  "web": { "enabled": true, "host": "0.0.0.0", "port": 8080,
           "controls": { "enabled": true, "token": "choose-a-token" } }
}
```
- `device`: the index from `valid.exe devices`. Run that first; each IP channel may list as its own device. Use `"0"` if only one shows.
- Relative paths are relative to the config file.
- Keep `host` `127.0.0.1` if you only look from the box itself. `0.0.0.0` exposes the UI on the network (no TLS), so set a token; with no token only a browser on the box can use the controls.
- To also play the generator out of the card, add `"output": {"type":"decklink","device":"1","preroll_frames":60,"format":"1080p59.94","level_dbfs":-20}` (device = the card's playback channel from `valid devices`). Copy the generator settings from the mock example. Genlock of the output is not done yet.
- Copy the `channel_labels` block from the example if you want the Grp labels.

## 6. Start at boot

Task Scheduler > Create Task `valid`: Run whether user is logged on or not; highest privileges. Trigger: At startup (add a 30 s delay so the driver is up). Action: `C:\valid\valid.exe`, arguments `run --config C:\valid\config\valid.json`, start in `C:\valid`. Settings: restart every 1 minute on failure, 999 attempts; untick "Stop the task if it runs longer than"; "Do not start a new instance". valid exits 0 only when asked to stop. A missing or dropped DeckLink input is retried every 5 s on its own and shows NO_INPUT with a reason.
Logs rotate daily (JSON lines, about 160 MB per day at 16 channels, 30 days kept).

## 7. First-run checklist (tomorrow)

1. `valid.exe version`, then `valid.exe devices`. Expect the DeckLink IP channels listed (a "no DeckLink driver" message means Desktop Video is not installed or needs a reboot).
2. **Smoke test with no hardware dependence:** `valid.exe run --config` the mock example. Open http://127.0.0.1:8080/. All 16 rows LOCKED means the binary is sane.
3. Desktop Video Setup: PTP locked, NMOS visible. In Cerebrum route a VALID generator stream (the real VALID/GLITS source, or valid's own via another box) to the card's receiver.
4. Run the real config in a console first (`stdout: true` is useful for the first run) and read the `start` line: it reports the format, channel count and the K_cal state.
5. Open the web UI. Expected: picture preview, a "2110" diagnostics line (PTP lock, flows), a "Transport" line, rows going LOCKED within about 10 s.
6. **Calibration.** There is no calibration command yet. With no K_cal, the log says `no K_cal for VALID <format> from a <source> source: readings are UNCAL` and rows show raw readings. That text gives you the exact format and source name for the entry. To calibrate: put the same VALID signal through a known-zero path (valid's own generator output looped back to its input through the switch, 0 offsets), let it settle, take the raw median reading, and enter it in `calibration.json`:
```json
{ "entries": [ { "mode": "VALID", "format": "1920x1080p59.94", "source": "<source from the log line>",
                 "k_cal_ms": 0.0, "measured": "2026-12-21", "note": "Desktop Video 16.6" } ] }
```
Use the exact `format` and `source` strings in the log line. Restart valid after editing. A K_cal measured from a file or the mock never applies to the card.
7. If a channel shows NO_TONE or the profile is refused, check the channel count and format first (the log names them).

## 8. Things to know

- Fewer than 16 channels is fine (Dec 18 change). valid warns once and marks silent channels NO_TONE.
- If the incoming format changes (a router take), valid shows no input until the configured `mode` returns. Change `mode` and restart for a new format.
- Cuts through a switcher no longer give false LOCKED readings (PR 50); expect brief re-lock.
- Two inputs: use `"inputs": [ {...}, {...} ]` instead of `"input"` (max 2). The IP HD Optical's two capture channels used as inputs leave no playback channel free for the generator unless the output is also a card channel; plan which of the card's channels does what.

## 9. Unproven on hardware (check, and tell me what you see)

- Whether the SDK's RTP timestamp is the sender's or the card's arrival sample. A grid-aligned source should read 0 lines, 0 px in the Transport line.
- The PTP DPLL margin unit is assumed to be ns.
- Capture latency (QR "Latency") should read near 0 ms with a cable loop.
- Format change, loss of PTP lock and audio gaps are coded as discontinuities but only mock-tested.
- Whether each IP channel enumerates as its own device and in what order.
- Output genlock and playout delay are not implemented/measured.
- Desktop Video 16.6 behaviour with NMOS under Cerebrum: confirm sender/receiver appear and IS-05 connects. This is entirely the card's job, not valid's.

## 10. If something goes wrong

- No video, no rows: check Cerebrum route, PTP lock, then `valid devices`.
- Dropped frames/discontinuities: Defender exclusions, power plan, PCIe slot width, other heavy processes.
- Rows show UNCAL: expected until section 7 step 6.
- Cannot change controls from another PC: the token, and the firewall.
- Send me the last `logs\valid.jsonl` start line plus a screenshot of Desktop Video Setup's status page and I can diagnose.

## 11. Using the same box for development

`setup-dev.ps1` (in the release zip and in `deploy/windows`) installs Git, GitHub CLI, Visual Studio Build Tools (C++), ffmpeg, Python 3.12 and Claude Code, adds a Defender exclusion for `C:\src`, optionally installs the Chrome Remote Desktop host, clones the repo into `C:\src\validanalyzer`, builds it, exports the test vectors and copies media and local config from a folder you name. Preview with `-WhatIf`. Still manual: `gh auth login`, signing in to Claude Code, and pairing Chrome Remote Desktop (remotedesktop.google.com/access). Keep dev builds in `C:\src` and the appliance in `C:\valid`; stop the `valid` task before a dev run on the card and use another web port (8081).
