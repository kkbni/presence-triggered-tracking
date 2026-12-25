# Setup and use

Everything needed to get the system running the first time, from bare
hardware to data in Grafana. For every later start, see `run.md`.

## 1. What you need

| Part | Role |
|---|---|
| M5Stack FIRE + Unit ToF (U010) on **Port A** + Unit PIR (U004) on **Port B** | Sensor node |
| Seeed XIAO ESP32S3 with its **Wi-Fi antenna attached** | Gateway |
| Laptop with Docker Desktop (WSL integration on) and a Wi-Fi hotspot | InfluxDB + Grafana |
| USB data cables (not charge-only) | flashing and consoles |

Plug the sensor units in **before** powering the node - the ToF is only
detected at boot. The XIAO kit's LoRa board is not used; if it is plugged
on, keep its antenna attached too.

## 2. Laptop: monitoring stack (once)

From `infra/` (Docker Desktop running, commands in WSL, no `sudo`):

```sh
cp .env.example .env                 # set GRAFANA_ADMIN_PASSWORD (any password you choose)
docker compose up -d
docker exec -it influxdb influxdb3 create token --admin
# paste the token into infra/influxdb_token (git-ignored)
TOKEN=$(cat influxdb_token)
docker exec -e INFLUXDB3_AUTH_TOKEN="$TOKEN" influxdb influxdb3 create database tracking
docker exec -e INFLUXDB3_AUTH_TOKEN="$TOKEN" influxdb influxdb3 create token --admin --name gateway --expiry 1y
# paste that one into infra/influxdb_token_gateway - it goes to the gateway (step 5)
```

Grafana (`http://localhost:3000`, user `admin`): **Connections → Data sources
→ InfluxDB**:

| Field | Value |
|---|---|
| Product | InfluxDB Enterprise 3.x |
| Query language | SQL |
| URL | `http://influxdb:8181` |
| Database | `tracking` |
| Token | the admin token |
| Insecure Connection | on |

## 3. Laptop: hotspot and firewall (once)

- **Windows → Settings → Network & internet → Mobile hotspot**: set a name
  and password, **Band 2.4 GHz** (the ESP32 has no 5 GHz). The laptop
  doesn't need internet - the gateway takes its clock from InfluxDB. The
  laptop's address on its hotspot is `192.168.137.1`.
- Allow Grafana and InfluxDB through the firewall (PowerShell as admin):

```powershell
New-NetFirewallRule -DisplayName "IoT Grafana + InfluxDB" -Direction Inbound -Protocol TCP -LocalPort 3000,8181 -Action Allow
```

- Check from a phone on the hotspot: `http://192.168.137.1:3000` shows the
  Grafana login, `http://192.168.137.1:8181/health` answers (even
  "unauthorized" is fine).

## 4. Build and flash

```sh
source ~/zephyrproject/.venv/bin/activate
export ZEPHYR_BASE=~/zephyrproject/zephyr
cd ~/IOT_labs/tracking

# gateway (XIAO) - needs wolfMQTT in gateway/deps/wolfmqtt (CMake prints the git clone command if missing)
west build -b xiao_esp32s3/esp32s3/procpu -d build/gateway gateway
west flash -d build/gateway --esp-device /dev/ttyACM0

# sensor node (FIRE)
west build -b m5stack_fire/esp32/procpu -d build/node sensor-node
west flash -d build/node --esp-device /dev/ttyACM1
```

These are the **development** builds (shell, info logs, asserts). Use them
for provisioning (step 5) and debugging. The **release** builds have no
shell and log only warnings and errors:

```sh
west build -b xiao_esp32s3/esp32s3/procpu -d build/gateway-release gateway -- -DFILE_SUFFIX=release
west build -b m5stack_fire/esp32/procpu   -d build/node-release    sensor-node -- -DFILE_SUFFIX=release
```

Flash a release build only after provisioning with the development build:
the Wi-Fi credentials and the InfluxDB token stay in flash.

Attach both boards to WSL first (PowerShell: `usbipd attach --wsl --busid <id>`;
for the XIAO add `--auto-attach`, its USB drops on every reset). Find which
`/dev/ttyACM*` is which by unplugging one.

Consoles: `picocom -b 115200 /dev/ttyACM0` for both boards. If the XIAO
restarts whenever picocom opens or closes, add `--noreset --lower-dtr --lower-rts`.

## 5. Provision the devices (once - stored in flash, survives reflashing)

**Gateway shell (XIAO):**

```
wifi cred list                              # delete old SSIDs: wifi cred delete <SSID>
wifi cred add -s "<hotspot name>" -k 1 -p "<hotspot password>"
uplink token <contents of infra/influxdb_token_gateway>
```

**Node shell (FIRE)** - the gateway's own network is open:

```
wifi cred list                              # delete old SSIDs: wifi cred delete <SSID>
wifi cred add -s fit-iot-gateway -k 0
```

Reset both afterwards.

## 6. Start-up (every time)

1. Laptop: Docker Desktop running (`docker compose up -d` in `infra/` if the
   stack is stopped), hotspot on.
2. **Gateway first.** Wait for:
   - `AP up: fit-iot-gateway on 192.168.4.1`
   - `Uplink got an IPv4 address`
   - `Uplink CONNECTING to http://192.168.137.1:8181`, `Clock set from InfluxDB: ...`
   - `Uplink CONNECTED - writing to database 'tracking'` (the XIAO's LED is on)
3. **Then the node.** Wait for `MQTT connected ... as 'fire1'` and
   `Subscribed to 'tracking/fire1/cmd/tof_period'`.

Any order works. When the gateway joins the hotspot, its AP may move to the
hotspot's channel and the node drops off for a moment; it rejoins by itself
(`Wi-Fi disconnected, rejoining every 5 s`) and sends its status, and the
gateway logs `Node online, period ... ms`.

## 7. Using it

- Nobody around: one ToF reading every 5 s.
- Wave sideways at the PIR: within a second the gateway logs `Motion`,
  `Command N: period 100 ms`, `Node confirmed command N`, and the ToF runs at
  10 Hz.
- 2 s (PIR hold) + 5 s (gateway hold) after the last motion it drops back to
  5 s.
- Without the laptop / hotspot (M1): the same rate switching still works -
  only the data in Grafana stops. Turn the hotspot off: the gateway logs
  `Uplink DISCONNECTED`, the LED goes off, waving still switches the node's
  rate. Turn it back on: within about 10 s `CONNECTING` (LED blinks), then
  `CONNECTED` (LED on) and data flows again. If the node drops off on the
  channel switch, it rejoins by itself within a few seconds.
- Reset the node: the gateway logs `Node offline` (its last will, about
  15 s later at most) and then `Node online` once it's back.
- Reset the gateway while the node is fast: the node rejoins and reports
  `period 100 ms`; the gateway resyncs it to what it should run.

Gateway LED: off = DISCONNECTED, blinking = CONNECTING, on = CONNECTED.

Gateway shell: `uplink show` - state, server, token set or not,
lines written / dropped.

## 8. Grafana dashboard

Import `infra/grafana-dashboard.json` (Dashboards → New → Import, pick the
InfluxDB data source). It has these panels, all on the same time axis:

| Panel | Shows |
|---|---|
| PIR motion (sensor A) | motion / no motion bar from `pir` |
| ToF distance (sensor B) | `mm` points from `tof` (valid readings only) |
| ToF sampling period | measured (`tof`), requested (`cmd`) and confirmed (`ack`) period, log scale |
| Sensor node online | online / offline bar from `status` |

It opens on the last 5 minutes and refreshes every 5 s. After changing it in
Grafana, export it again (Export → Export for sharing externally) over
`infra/grafana-dashboard.json`.

## 9. Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Node: `No stored Wi-Fi credential` | step 5 not done on the node, then reset it |
| Node: `Wi-Fi connection failed` / no IP | gateway not up yet, or wrong credential (`wifi cred list`) |
| Node: `ToF not ready` | ToF not in Port A at boot - plug it in, reset |
| Gateway: no `Uplink got an IPv4 address` | wrong hotspot credential, or hotspot on 5 GHz |
| Gateway: `Uplink Wi-Fi connect failed: -1` once at boot | harmless - a retry overlapped the driver's own attempt, the next one connects |
| Gateway: `Uplink Wi-Fi disconnected` every ~13 s | an old or wrong hotspot credential - `wifi cred list`, delete it, add the right one |
| Gateway: `No valid date header from InfluxDB` | something other than InfluxDB answers on port 8181 |
| Gateway: `Cannot connect to InfluxDB` | firewall (step 3) or Docker stack not running |
| Gateway LED keeps blinking (CONNECTING) | hotspot is up but InfluxDB isn't reachable / token wrong - see the log line above it |
| Gateway: `InfluxDB returned HTTP 401` | wrong token - `uplink token ...` again |
| Gateway: `InfluxDB returned HTTP 404` / `400` | database `tracking` missing (step 2) |
| XIAO console disappears | normal on every reset - re-open picocom (`--auto-attach` keeps it in WSL) |
| No data in Grafana but `uplink show` counts up | dashboard time range, or the data source's database name |

## 10. SBOM

`./sbom.sh` builds both apps in the release configuration and writes their
SPDX files to `sbom/gateway/` and `sbom/sensor-node/`.

It needs every project in the west workspace to be downloaded. If it fails
with `rev-parse manifest-rev`, finish the interrupted download once:

```sh
cd ~/zephyrproject && west update hostap liblc3
```
