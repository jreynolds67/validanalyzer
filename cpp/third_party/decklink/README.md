# Blackmagic DeckLink SDK headers (16.6)

The `include` folders of the Blackmagic Desktop Video / DeckLink SDK 16.6,
copied unmodified for Windows (`.idl`, compiled by MIDL at build time),
macOS and Linux (`.h` + `DeckLinkAPIDispatch.cpp`).

Licence: every file carries Blackmagic Design's own permissive header
("Permission is hereby granted ... to use, reproduce, display, distribute,
sub-license ..."), which requires that the copyright notice and licence
statement stay in all copies. Clause 0.1 of the SDK's End User License
Agreement exempts exactly these three folders (`/Mac/Include`,
`/Win/Include`, `/Linux/Include`) from the EULA's restrictive clauses
(1, 4.3, 4.4, 5, 7, 8), so they may be redistributed in source form. The
rest of the SDK (samples, documentation, the EULA itself) is **not**
vendored and must not be: get it from
https://www.blackmagicdesign.com/desktopvideo_sdk.

Only `cpp/src/decklink/sdk_card.cpp` may include these headers (spec 5.2b).
The runtime library ships with Blackmagic Desktop Video, which must be
installed on the appliance; the binary loads it at run time and reports
"no DeckLink driver" when it is absent.

To update: replace the three `include` folders from a newer SDK, then
rebuild with `-DVALID_DECKLINK=ON` on each platform.
