# Phone app change: new error code 8, "put the device in pairing mode"

Ripple rev 9.0 firmware adds one code to the **Ripple Control** GATT service. Nothing else
in the service changes: same UUIDs, same payload layouts, same payload version (`0x01`).

## Background

The nRF and the earbuds each keep pairing keys. Sometimes the two copies stop matching.
The nRF then deletes its copy, but the earbuds won't accept a new connection until the user
puts them in **pairing mode**. Before this change the user only saw a generic timeout or
"Bluetooth error" after up to 60 s, with no hint what to do.

Now the nRF detects this case, waits **30 s** for the earbuds to show up in pairing mode,
and connects as soon as they do. Code 8 tells the user to act while it waits, and tells
them what went wrong if they don't.

## The code

| Value | Name | Where it appears |
|---|---|---|
| 8 | `PAIRING_NEEDED` | `error` byte of the **Status** characteristic (`35d50002-…`) |

It never appears in a **Result** notification: the CONNECT command still gets `0` (OK)
right away, as today. Code 7 stays "bad payload version".

Status `error` is now meaningful with two `link_state` values:

| link_state | error | Meaning | Suggested UI |
|---|---|---|---|
| 2 connecting | 8 | Waiting up to 30 s for the earbuds in pairing mode. The attempt is still running. | Keep the "connecting" spinner and add, prominently: **"Your earbuds need to pair again. Put them in pairing mode now."** Optionally a 30 s countdown. Keep the Cancel / DISCONNECT button. |
| 5 error | 8 | Gave up: the earbuds never appeared in pairing mode. | Error: **"Couldn't reconnect to your earbuds. Put them in pairing mode, then scan and connect again."** |

All other combinations are unchanged. Until now `error` was always 0 when `link_state` was
not 5. An app that only reads `error` when `link_state == 5` will miss the first row, so
check `error` in state 2 as well.

## Typical sequence (Status notifications)

```
link_state 2, error 0     CONNECT accepted
link_state 3, error 0     link up
link_state 2, error 8     earbuds rejected our keys -> "put them in pairing mode now"
  then either
link_state 2, error 0     earbuds seen in pairing mode, fresh connection started
link_state 3 ... 4        connected ... streaming (as normal)
  or, 30 s later
link_state 5, error 8     gave up -> "put them in pairing mode, scan and connect again"
link_state 1 / 0          back to scanning / idle (as after any failure)
```

The whole attempt can now take up to about 2.5 minutes in the worst case (one 60 s
attempt, 30 s wait, a new 60 s attempt). If the app has its own connect timeout, it
should restart that timeout when it sees `link_state 2, error 8`, or allow at least 160 s.

## Testing without real earbuds

On the Raspberry Pi (no nRF needed):

```
python ripple_app.py --test-ble
```

In the app, scan, then connect to **"Fake Right Aid"**. The fake case sends:
link_state 2 → 3 (after 1.5 s) → **2 with error 8** (after 4 s) → **5 with error 8** (after
14 s) → 0. "Fake Left Aid" still connects and streams normally.

## Checklist

- [ ] Add code 8 to the app's result/error code table.
- [ ] Show the "pairing mode now" message on `link_state 2` + `error 8`.
- [ ] Show the "pairing mode, then connect again" error on `link_state 5` + `error 8`.
- [ ] Don't let an app-side connect timeout fire during the 30 s wait.
- [ ] Test with "Fake Right Aid" in `--test-ble`.
- [ ] Update `app/ripple-app-CLAUDE.md` (the GATT spec) with the table above.
