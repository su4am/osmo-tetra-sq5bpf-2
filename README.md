# osmo-tetra-sq5bpf-2 — TETRA receiver with extended MAC/PHY patches

This is a fork of [sq5bpf/osmo-tetra-sq5bpf](https://github.com/sq5bpf/osmo-tetra-sq5bpf),
which is itself a fork of the upstream [Osmocom TETRA MAC/PHY stack](https://gitea.osmocom.org/tetra/osmo-tetra).

## What is new in this fork

### 1. Dual-socket TRA output

Upstream tetra-rx sends a single UDP stream (`TETRA_HACK_PORT`) to telive. This fork
opens a second socket on `TETRA_HACK_PORT + 1` that carries only unencrypted (cleartext)
frames, so encrypted and cleartext calls can be monitored independently.

- Socket 1 (`TETRA_HACK_PORT`): all traffic frames
- Socket 2 (`TETRA_HACK_PORT + 1`): cleartext frames only

This lets you run two telive-2 instances simultaneously without interference.

### 2. Per-usage-marker SSI tracking

TETRA channels are multiplexed by usage marker (0–63). This fork tracks the SSI
(subscriber identity) and encryption mode per usage marker slot (`ssi_idx[64]`,
`voice_encr_idx[64]`), set from D-MLE RESOURCE assignment messages. This ensures the
correct per-subscriber key is used when multiple calls share the same physical channel.

### 3. CCK hyperframe-number guard

Some networks encode `CCK_ID` in the hyperframe-number field of SYSINFO rather than
the actual hyperframe number. Without a guard the keystream derivation uses the wrong
HN and decryption silently fails.

This fork only updates `tcs->hn` from SYSINFO when `sid.cck_valid_no_hf == 0`:

```c
if (!sid.cck_valid_no_hf)
    tcs->hn = sid.hyperframe_number;
```

### 4. Stability patches (P1–P7)

- VFRAME diagnostic logging (P1–P3)
- PDU type guard: only reads ENCR bits from Type-3 PDUs (P4)
- Per-burst ENCR replaces stale signalling state (P5)
- `voice_encr_idx[]` initialisation fix (P6)
- CCK-id guard removal from Pass 0 key lookup (P7)

### 5. SIGHUP config reload

Send `SIGHUP` to a running tetra-rx process to reload configuration without restarting
the pipeline:

```bash
kill -HUP $(pgrep tetra-rx)
```

### 6. Frequency helper library

`src/tetra_common.c` provides:

- `tetra_dl_carrier_hz(arfcn, offset)` — downlink frequency in Hz for any ARFCN
- `tetra_ul_carrier_hz(arfcn, offset)` — uplink frequency in Hz

Used by the frequency-info socket messages sent to telive.

## Build

```bash
# install dependencies (Debian/Ubuntu)
sudo apt install build-essential libtalloc-dev libosmocore-dev socat

# build
autoreconf -i
./configure
make -j$(nproc)
```

The main binary is `src/tetra-rx`.

## Environment variables

| Variable | Description |
|----------|-------------|
| `TETRA_HACK_IP` | IP address for telive UDP output (default `127.0.0.1`) |
| `TETRA_HACK_PORT` | Base UDP port |
| `TETRA_HACK_RXID` | Receiver ID embedded in every TRA header (0–255). Use distinct values per SDR. |
| `TETRA_HACK_CARRIER` | ARFCN of the downlink carrier (used for FREQINFO display only) |

## Typical pipeline
GNURadio (SDR source)
│ UDP floats
▼
simdemod3_py3.py (osmo-tetra-sq5bpf demodulator)
│ unpacked bits
▼
tetra-rx (this repo)
│ UDP TRA frames: PORT (all) + PORT+1 (cleartext)
▼
telive-2 (audio player / display)

Run one decoder instance per physical carrier.

## Credits

- Jacek Lipkowski / SQ5BPF — osmo-tetra-sq5bpf, telive
- MidnightBlueLabs — TETRA_crypto library
- Harald Welte / Osmocom — original osmo-tetra MAC/PHY stack

## License

`src/crypto/tetra_crypto.[ch]` — © 2023 MidnightBlueLabs, AGPL-3.0.  
All other new/modified files in this fork — AGPL-3.0 (same as upstream osmo-tetra).
