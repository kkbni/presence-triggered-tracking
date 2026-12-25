# Running it (after the first setup)

Everything from `setup.md` is done once and stays: the Wi-Fi credentials and
the InfluxDB token are in the boards' flash, the database, the Grafana data
source and the dashboard are in `infra/data/`. Every later start is just this.

## 1. Laptop

1. Start **Docker Desktop** and wait until it says it's running.
2. In WSL:
   ```sh
   cd ~/IOT_labs/tracking/infra
   docker compose up -d
   docker compose ps          # influxdb, grafana, explorer: Up
   ```
3. Turn on the **Mobile hotspot** (same name and password as provisioned,
   2.4 GHz). Its address is always `192.168.137.1`. The laptop doesn't need
   internet.

## 2. Boards

Only one USB cable is needed: the boards only need power to run. The FIRE
runs on its battery, the XIAO on any USB power (laptop, charger, power bank).

1. **Gateway (XIAO) on the laptop's USB**, so its log is visible. In
   PowerShell (admin):
   ```powershell
   usbipd list                                         # find the XIAO's BUSID
   usbipd attach --wsl --busid <BUSID> --auto-attach
   ```
   In WSL:
   ```sh
   picocom -b 115200 /dev/ttyACM0
   ```
   Press its reset button to restart it (the console drops for a moment on
   every reset, so the first lines can be missed - `uplink show` tells the
   state anyway). Wait for:
   - `AP up: fit-iot-gateway on 192.168.4.1`
   - `Uplink got an IPv4 address`
   - `Clock set from InfluxDB: ...`
   - `Uplink CONNECTED - writing to database 'tracking'` (LED on)
2. **Node (FIRE) on battery:** press the power button on its left side once
   (sensors plugged in before that). Within ~10 s the gateway logs
   `Node online, period 5000 ms`, and a `local: received on
   'tracking/fire1/tof'` line every 5 s.

If the FIRE's battery is flat, swap: FIRE on the cable, XIAO on a charger.
Then only the node's log is visible (`MQTT connected ... as 'fire1'`).

## 3. Watch it

Open `http://localhost:3000/d/tracking`. Wave at the PIR: the PIR bar goes
red, the ToF points get dense, the period panel steps 5000 → 100 and back
about 7 s after the last motion. The gateway logs `Motion`, `Command N:
period 100 ms`, `Node confirmed command N`, then `No motion for 5 s`.

`uplink show` in the gateway shell prints the uplink state and how many lines
were written / dropped.

## 4. Lab demo order

| Show | How |
|---|---|
| F1, F2 | `local: received on ...` lines in the gateway log, PIR and ToF panels |
| F3 | wave → `Command N: period 100 ms`, ToF points get dense |
| F4 | `Node confirmed command N`, requested and confirmed points in the period panel |
| F5 | the dashboard: PIR and ToF on one time axis |
| M1 | hotspot off → `Uplink DISCONNECTED`, LED off, waving still switches the rate (gateway log). Hotspot on → LED blinks, `CONNECTED`, data again |
| Robustness | reset the node → `Node offline`, then `Node online`; reset the gateway while fast → `Resync: ...` |
| C2 | the release build (see below) |

## 5. After changing the code

```sh
source ~/zephyrproject/.venv/bin/activate
export ZEPHYR_BASE=~/zephyrproject/zephyr
cd ~/IOT_labs/tracking

west build -b xiao_esp32s3/esp32s3/procpu -d build/gateway gateway
west flash -d build/gateway --esp-device /dev/ttyACM0

west build -b m5stack_fire/esp32/procpu -d build/node sensor-node
west flash -d build/node --esp-device /dev/ttyACM0
```

Flashing keeps the credentials and the token. Release builds: add
`-d build/<name>-release ... -- -DFILE_SUFFIX=release` (`setup.md` step 4).
Before submitting, regenerate the SBOM with `./sbom.sh`.

## 6. When something has to be provisioned again

| Changed | Do (development build, shell) |
|---|---|
| Hotspot name or password | gateway: `wifi cred delete <old>`, `wifi cred add -s "<new>" -k 1 -p "<password>"`, reset |
| InfluxDB token (expired after 1 year, or `infra/data/` deleted) | create a new one (`setup.md` step 2), gateway: `uplink token <token>` |
| `infra/data/` deleted | the whole of `setup.md` step 2, then import the dashboard again |
| A board's flash erased | `setup.md` step 5 for that board |

## 7. Shutting down

```sh
cd ~/IOT_labs/tracking/infra && docker compose stop
```

`stop` keeps all data (`down` does too, it only removes the containers).
Turn the hotspot off, and the FIRE off with a quick double press of its power button.

## 8. Quick fixes

| Symptom | Fix |
|---|---|
| No `/dev/ttyACM*` | `usbipd attach` again (new USB port = new BUSID) |
| XIAO console disappears on reset | normal - open picocom again (`--auto-attach` keeps the device in WSL) |
| XIAO restarts when picocom opens or closes | add `--noreset --lower-dtr --lower-rts` to picocom |
| Gateway LED blinking for long | Docker not running, or firewall - a phone on the hotspot should open `http://192.168.137.1:8181/health` |
| LED off, no `Uplink got an IPv4 address` | hotspot off, or on 5 GHz |
| Gateway never logs `Node online` | FIRE off / battery flat, or ToF/PIR unplugged at boot (FIRE log) |
| Grafana empty | time range "Last 5 minutes", refresh; `uplink show` counts written lines |

More in `setup.md` section 9.
