# PSU recorder (host side)

Records the ZK10022B controller's on-device sample ring into SQLite so a charge, a burn-in or a load test can be summarised, exported and plotted afterwards. It also ships a small read-only MCP server (`psu_history_mcp.py`) so an agent can read the history later.

Python 3 standard library only (developed and tested with 3.13). `matplotlib` is optional and used only for PNG plots; the SVG writer is hand-written and always works.

The recorder only ever calls two **read-only** tools, `psu_recent_samples` and `psu_status`. It cannot switch the output or change a set-point.

It works against the recording contract in `docs/esp32-tools-v2.md` section 1: `psu_recent_samples {count, since}` returning `{boot_id, period_ms, latest_seq, oldest_seq, dropped, samples:[[seq, age_ms, v_out, i_out, p_out, flags], ...]}`. A firmware that still returns the older row shape (no `seq`) is not supported.

## Quick start (no hardware)

```sh
cd recorder
python3 -m psu_recorder record --fake --db demo.sqlite --label "demo charge" --duration 60   # simulated clock, instant
python3 -m psu_recorder runs --db demo.sqlite
python3 -m psu_recorder summary 1 --db demo.sqlite
python3 -m psu_recorder export 1 --csv demo.csv --db demo.sqlite
python3 -m psu_recorder plot 1 --out demo.svg --db demo.sqlite      # or demo.png (needs matplotlib)
# gaps in the picture: a link outage at 40-52 s and a reboot at 80 s
python3 -m psu_recorder record --fake --db gaps.sqlite --label gaps --duration 120 --fake-scenario "reboot@80,outage@40-52"
```

`--fake` runs the built-in fake firmware (`psu_recorder/fake.py`, a model of the contract) on a simulated clock, so 60 simulated seconds take milliseconds. It exists for demos and tests.

## Recording

```sh
# the firmware simulator (or any stdio MCP server that speaks the contract), real time
python3 -m psu_recorder record --stdio "/path/to/zk_sim --load 5" --db runs.sqlite --label "sim load 5R"

# through the gateway (MCP Streamable HTTP); the bearer token comes from the environment ONLY
export PSU_GATEWAY_TOKEN=...            # see "Gateway token" below; never put it on a command line
python3 -m psu_recorder record --url https://GATEWAY_HOST/mcp --tool-prefix lab-psu_ \
        --db runs.sqlite --label "LiFePO4 pack 1" --duration 7200
```

Flags: `--duration S` (default: until SIGINT/SIGTERM), `--poll S` (base interval, default 20), `--status-every S` (default 30), `--timeout S` (per call, default 15), `--notes TEXT`.

Stop with Ctrl-C or `kill` (SIGTERM): the loop finishes with a last catch-up poll and closes the run (`ended_utc` set). `kill -9` leaves `ended_utc` empty; the data written so far is intact (each poll is committed).

### What the loop does

- Polls `psu_recent_samples {since: last_seq, count: 200}`. The first poll has no `since` and takes the newest 200 samples.
- Sample wall time = midpoint of (request sent, response received) minus `age_ms`. Accuracy is about half the round-trip time; a warning is logged when a round trip exceeds 2 s.
- De-duplicates by (boot_id, seq): rows already seen are ignored, and the table has `UNIQUE(segment_id, seq)`.
- `dropped > 0`: records a `dropped` gap and keeps going. The poll interval is halved (down to 10 % of the base), then relaxed again after clean cycles.
- `boot_id` changed: starts a new **segment**, records a `reboot` gap, and immediately re-polls from seq 0 so the new boot is recorded from its first sample. The unpolled tail of the previous boot is lost; the plot shades that span.
- Seq-adjacent samples more than 3x the period apart (link outage on the supply side, or a stalled recorder): records a `time` gap.
- Poll interval = `min(--poll, 60 % of the ring span)` so the ring cannot overflow. The span comes from the device's `latest_seq - oldest_seq` x `period_ms`: **since firmware 0.3.2 the ring holds 1200 samples = 4 minutes** (it was 2400 / 8 minutes), so the cap is 144 s and the default `--poll 20` is well inside it (it tolerates ~6 consecutive missed polls, or one stall of up to ~220 s, without a `dropped` gap; tests pin this). Raise the poll only knowingly: anything above 144 s is shortened automatically; a full page of 200 rows triggers an immediate follow-up poll (catch-up).
- Transient errors (timeouts, HTTP 5xx, process death) back off 1, 2, 4, ... up to 30 s (never beyond 60 % of the ring span) and recording continues. The stdio child is respawned; the HTTP session is re-initialised on a 404.
- Every 30 s a `psu_status` snapshot is stored in `status_snapshots`.

### Exit codes

| code | meaning |
|---|---|
| 0 | clean stop (duration reached or SIGINT/SIGTERM) with at least one sample |
| 1 | runtime/config error: `PSU_GATEWAY_TOKEN` not set, plain `http://` to a non-loopback host, unknown run, database not found, matplotlib missing for a `.png` |
| 2 | usage error (bad flags) |
| 3 | `record` stopped cleanly but recorded no sample (source never worked) |
| 4 | the gateway rejected the token (HTTP 401/403); data recorded so far is kept |

## Reporting

- `runs`: one line per run.
- `summary RUN|latest [--json]`: duration, samples, segments, gaps by kind, min/max/mean V and I (mean over samples), peak power, **energy (Wh)** and **charge (Ah)**.
  Energy and charge are trapezoid integrals of `v*i` and `i` over the sample timestamps, matching the device-side definition in `docs/esp32-tools-v2.md` section 3. They are never integrated across a reboot (segment boundary) nor across a time gap larger than 3x the period; the summary says how many such gaps were skipped and for how many seconds, and that the totals therefore undercount. Currents below about 0.05 A read as 0 on the supply, so small loads are undercounted too.
- `export RUN --csv FILE`: `segment_id, boot_id, seq, t_utc_ms, t_utc, t_s, age_ms, v_out, i_out, p_out, flags, output_on, cc, fault_code`.
- `plot RUN --out FILE.svg|FILE.png`: V (top) and I (bottom) over time; CC periods shaded orange, time/dropped gaps red, reboots as a purple band plus dashed marker; lines break at gaps; long runs are min/max downsampled so peaks stay visible.

## Database

SQLite, WAL mode: `runs(id, label, started_utc, ended_utc, source, notes, period_ms)`, `segments(id, run_id, boot_id, first_seq, started_utc)`, `samples(run_id, segment_id, seq, t_utc_ms, age_ms, v, i, p, flags)` with `UNIQUE(segment_id, seq)`, `gaps(id, run_id, segment_id, after_seq, kind, detail)` (`kind` is `dropped`, `time` or `reboot`), `status_snapshots(id, run_id, t_utc_ms, json)`. `period_ms` on `runs` is the one column beyond the minimal schema (the summary needs the period to recognise gaps). The database never contains credentials.

## Gateway token

The HTTP source needs a bearer token for the gateway, in `$PSU_GATEWAY_TOKEN`.

- The owner creates it in the gateway portal through a one-time link, scoped to the `lab-psu` server only. **Never paste it into a chat or a command line**; export it in the shell that runs the recorder, or load it from a file with restrictive permissions (`export PSU_GATEWAY_TOKEN=$(cat ~/.config/psu/token)`).
- The recorder never prints, logs or stores it. Error messages are scrubbed of it, redirects are not followed (so the header cannot be forwarded elsewhere), and it refuses to send it over plain `http://` except to `localhost`/`127.0.0.1`.
- Revoke and re-create the token in the portal if it is ever exposed.
- This is a different credential from the firmware's tunnel token (`mgt_...`, typed on the unit) and from the tunnel token used to publish the history server below.

### HTTP flow and caveats

- MCP Streamable HTTP: `initialize`, `notifications/initialized`, then `tools/call`; JSON or SSE responses; `Mcp-Session-Id` and `MCP-Protocol-Version` are sent once the server returns them; the session is DELETEd on exit (best effort).
- Gateway tool names are `<server>_<tool>` or `<server>.<tool>` depending on the gateway version, so the prefix is a flag: `--tool-prefix lab-psu_` (default) or `--tool-prefix lab-psu.`. Check the real names in the portal's tool list for the `lab-psu` server. `https://GATEWAY_HOST/mcp` is a placeholder: use the endpoint the portal shows for the token.
- **The HTTP path has only been exercised against a local fake server in the tests, never against the real gateway.** The first live run should be a short one (`--duration 60`) while watching the stderr log.
- A very slow link degrades timestamp accuracy (midpoint estimate); keep the recorder on a host with a stable path to the gateway.

## History MCP server

`psu_history_mcp.py --db runs.sqlite` is a stdio MCP server (hand-written JSON-RPC, one message per line, no SDK, no network) with three read-only tools (`readOnlyHint: true`):

| tool | input | output |
|---|---|---|
| `psu_history_runs` | none | runs with sample/segment/gap counts |
| `psu_history_summary` | `{run}` | the same fields as `summary --json` |
| `psu_history_samples` | `{run, max_points 1..500 (default 200), from_s?, to_s?}` | `{columns, rows, total_in_range, returned, downsampled, gaps}`; rows `[segment, seq, t_s, v, i, p, flags]`, `t_s` = seconds since the run's first sample |

More than `max_points` samples are downsampled by buckets that keep the min and max of V, I and P, so spikes and dips survive. Out-of-range arguments are rejected with an error result, never clamped. The database is opened read-only for each request, so the server can run while a recording is in progress.

To publish it through the gateway later (not done here), use the gateway's tunnel with a **tunnel token** created for this purpose:

```sh
export MCP_GATEWAY_TUNNEL_TOKEN=mgt_...        # from the portal, never on the command line
export MCP_GATEWAY_URL=https://GATEWAY_HOST
mcp-gateway tunnel --stdio "python3 /path/to/recorder/psu_history_mcp.py --db /path/to/runs.sqlite"
```

Then register the tunnel as a server in the portal (as for the firmware tunnel in `docs/esp32-bringup.md`).

## Tests

```sh
python3 -m unittest discover -s recorder -v      # from the repository root
```

All tests are hardware-free: a fake firmware on a virtual clock, a tiny stdio fake MCP server, and a local `127.0.0.1` HTTP fake server (JSON and SSE, session ids, token checks, hostile error bodies that echo the token). A canary-token test greps CLI output, log records, the database files, CSV and SVG for the token.

## Not verified

- The live HTTP path against the real gateway (tool naming, token scoping, SSE framing, session behaviour).
- The real firmware or simulator on the v2 recording contract (this was built against the contract, not against the implementation).
- Long soak runs on a real link.
