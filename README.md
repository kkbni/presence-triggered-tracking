# Presence-triggered tracking

BIE-IOT final assignment. A PIR motion sensor (sensor A) switches the sampling
period of a ToF distance sensor (sensor B) between **5000 ms** (nobody around)
and **100 ms** (motion). When motion stops, the gateway waits **5 s** and
switches it back. The sensor node confirms every change. All data ends up in
InfluxDB and Grafana, where the PIR going high and the ToF points getting
dense can be seen on one time axis.

![The whole setup](docs/photos_ready/overview.jpg)

## How it works

The PIR covers a wide area and notices someone first. The ToF then measures
the distance in a narrow beam. Distances in the picture are not to scale.

<img src="docs/photos_ready/sensor-coverage.jpg" alt="Area covered by each sensor" width="450">

## Results

Motion makes the ToF points dense:

![PIR and ToF in Grafana](docs/photos_ready/grafana-sensors.png)

The sampling period switches between 5 s and 100 ms:

![Sampling period in Grafana](docs/photos_ready/grafana-period.png)

One switch in the gateway's log:

```
local: received on 'tracking/fire1/pir': {"motion":1}
[00:07:56.356,000] <inf> control: Motion
[00:07:56.356,000] <inf> control: Command 21: period 100 ms
local: received on 'tracking/fire1/cmd/tof_period': {"id":21,"period_ms":100}
local: received on 'tracking/fire1/ack/tof_period': {"id":21,"period_ms":100,"state":"MODIFIED"}
[00:07:56.531,000] <inf> control: Node confirmed command 21: period 100 ms
```

## Architecture

```mermaid
flowchart TB
    subgraph NODE["Sensor node: M5Stack FIRE (sensor-node/)"]
        N_PIRHW[/"PIR U004<br/>Port B, GPIO36"/]
        N_TOFHW[/"VL53L0X ToF U010<br/>Port A, I2C 0x29"/]
        N_ISR["pir_isr<br/>GPIO interrupt"]
        N_PIRWQ["edge_work + heartbeat_work<br/>system workqueue"]
        N_TMR["tof_timer<br/>k_timer"]
        N_TOFTH["tof_thread<br/>waits on tof_sem, reads I2C"]
        N_RATE["rate_thread<br/>SMF NORMAL_RATE / MODIFIED_RATE"]
        N_MQTT["mqtt_thread<br/>Zephyr MQTT client"]
        N_WIFI["main + wifi_retry_work<br/>Wi-Fi STA"]

        N_PIRC(["pir_chan"])
        N_TOFC(["tof_chan"])
        N_CMDC(["rate_cmd_chan"])
        N_ACKC(["rate_ack_chan"])
        N_STC(["rate_state_chan"])

        N_PIRHW --> N_ISR
        N_ISR -->|"k_work_submit"| N_PIRWQ
        N_PIRWQ --> N_PIRC
        N_TMR -->|"k_sem_give"| N_TOFTH
        N_TOFHW --> N_TOFTH
        N_TOFTH --> N_TOFC
        N_PIRC & N_TOFC & N_ACKC -->|"mqtt_sub"| N_MQTT
        N_MQTT --> N_CMDC
        N_CMDC -->|"rate_sub"| N_RATE
        N_RATE --> N_ACKC
        N_RATE --> N_STC
        N_STC -.->|"read for status"| N_MQTT
        N_RATE -.->|"tof_set_period()"| N_TMR
        N_WIFI -.->|"IPv4 up: net_ready sem"| N_MQTT
    end

    subgraph GW["Gateway: Seeed XIAO ESP32S3 (gateway/)"]
        G_AP["Wi-Fi AP + DHCP server<br/>fit-iot-gateway, 192.168.4.1"]
        G_BRK["main thread<br/>wolfMQTT broker :1883"]
        G_LC["local_client_thread<br/>wolfMQTT client to 127.0.0.1"]
        G_CTL["control_lis listener<br/>+ hold_work, retry_work"]
        G_FWD["fwd_lis listener"]
        G_FQ[("fwd_q<br/>k_msgq")]
        G_NM["net_mgmt callback<br/>STA events"]
        G_EQ[("evt_q<br/>k_msgq")]
        G_UPL["uplink_thread<br/>SMF DISCONNECTED / CONNECTING / CONNECTED"]
        G_LED["led_lis listener + blink_timer<br/>LED"]

        G_PIRC(["pir_chan"])
        G_TOFC(["tof_chan"])
        G_ACKC(["ack_chan"])
        G_STC(["status_chan"])
        G_CMDC(["cmd_chan"])
        G_USC(["uplink_state_chan"])

        G_BRK <-->|"MQTT loopback"| G_LC
        G_LC --> G_PIRC & G_TOFC & G_ACKC & G_STC
        G_PIRC & G_ACKC & G_STC --> G_CTL
        G_CTL --> G_CMDC
        G_CMDC -->|"cmd_sub"| G_LC
        G_PIRC & G_TOFC & G_ACKC & G_STC & G_CMDC --> G_FWD
        G_FWD --> G_FQ
        G_FQ --> G_UPL
        G_NM --> G_EQ
        G_EQ --> G_UPL
        G_UPL --> G_USC
        G_USC --> G_LED
    end

    subgraph LAPTOP["Laptop: Windows hotspot 192.168.137.1 + Docker (infra/)"]
        L_DB[("InfluxDB 3 Core :8181<br/>database tracking")]
        L_GRAF["Grafana :3000"]
        L_DB --> L_GRAF
    end

    N_WIFI -.->|"joins"| G_AP
    N_MQTT <==>|"MQTT over the gateway's AP<br/>pir, tof, ack, status / cmd"| G_BRK
    G_UPL ==>|"HTTP POST /api/v3/write_lp<br/>STA on the hotspot"| L_DB

    classDef chan fill:#fff3cd,stroke:#b58900,color:#000
    classDef exec fill:#dbeafe,stroke:#1e40af,color:#000
    classDef hw fill:#e5e7eb,stroke:#4b5563,color:#000
    class N_PIRC,N_TOFC,N_CMDC,N_ACKC,N_STC,G_PIRC,G_TOFC,G_ACKC,G_STC,G_CMDC,G_USC chan
    class N_ISR,N_PIRWQ,N_TMR,N_TOFTH,N_RATE,N_MQTT,N_WIFI,G_BRK,G_LC,G_CTL,G_FWD,G_NM,G_UPL,G_LED exec
    class N_PIRHW,N_TOFHW,G_AP hw
```

Blue: threads, interrupts, timers, work items and zbus listeners. Yellow: zbus
channels; an arrow from a channel names the message subscriber
(`mqtt_sub`, `rate_sub`, `cmd_sub`) where it isn't a listener. Cylinders:
message queues and the database. Dotted arrows are direct calls or signals,
thick arrows are network links.

### Threads and execution contexts

| App | Thread / context | Stack, priority | Job |
|---|---|---|---|
| node | `tof_thread` | 2 KB, 5 | Woken by `tof_timer` through `tof_sem`, reads the ToF over I2C |
| node | `rate_thread` | 2 KB, 6 | Rate SMF, handles every command from `rate_sub`, sends the ack |
| node | `mqtt_thread` | 4 KB, 5 | The only MQTT user: connect, subscribe, publish everything from `mqtt_sub`, parse commands |
| node | system workqueue | | PIR edge and heartbeat, Wi-Fi rejoin |
| gateway | main thread | 4 KB | `MqttBroker_Run()` |
| gateway | `local_client_thread` | 4 KB, 7 | Loopback MQTT client; `control_lis` and `fwd_lis` run here when it publishes |
| gateway | `uplink_thread` | 4 KB, 8 | Uplink SMF, waits on `evt_q`, HTTP writes from `fwd_q` |
| gateway | system workqueue | | `hold_work`, `retry_work` (control), reset-cause log |

### zbus channels

| App | Channel | Published by | Observed by |
|---|---|---|---|
| node | `pir_chan` | `pir.c` work items | `mqtt_sub` |
| node | `tof_chan` | `tof_thread` | `mqtt_sub` |
| node | `rate_cmd_chan` | `mqtt_thread` | `rate_sub` |
| node | `rate_ack_chan` | `rate_thread` | `mqtt_sub` |
| node | `rate_state_chan` | `rate_thread` | none, read by `mqtt_thread` for the status message |
| gateway | `pir_chan`, `ack_chan`, `status_chan` | `local_client_thread` | `control_lis`, `fwd_lis` |
| gateway | `tof_chan` | `local_client_thread` | `fwd_lis` |
| gateway | `cmd_chan` | `control_lis`, `hold_work`, `retry_work` | `cmd_sub`, `fwd_lis` |
| gateway | `uplink_state_chan` | `uplink_thread` | `led_lis` |

- **Sensor node** joins the gateway's own Wi-Fi network and talks MQTT to the
  broker running on the gateway.
- **Gateway** runs the Wi-Fi AP, the MQTT broker and the PIR → ToF logic, plus
  a second Wi-Fi interface (STA) that joins the laptop's hotspot and writes the
  data to InfluxDB over HTTP.
- **Works offline:** everything the node needs (AP, broker, control logic) lives on the
  gateway. When the hotspot or InfluxDB is down, only the forwarding stops.

### MQTT topics

| Topic | Direction | Payload | QoS |
|---|---|---|---|
| `tracking/fire1/pir` | node → gw | `{"motion":1}` on change and every 5 s | 0 |
| `tracking/fire1/tof` | node → gw | `{"mm":734,"valid":1,"period_ms":100}` | 0 |
| `tracking/fire1/cmd/tof_period` | gw → node | `{"id":17,"period_ms":100}` | 1 |
| `tracking/fire1/ack/tof_period` | node → gw | `{"id":17,"period_ms":100,"state":"MODIFIED"}`, the period actually applied | 1 |
| `tracking/fire1/status` | node → gw | `{"online":1,"state":"NORMAL","period_ms":5000}` on connect, `{"online":0}` as last will | 1 |

The gateway resends a command if no ack arrives within 3 s (3 retries). When
the node comes back online, the gateway compares the reported period with the
one it should run and resends the command if they differ.

### Data in InfluxDB

The gateway batches the messages about once a second and sends
`POST /api/v3/write_lp?db=tracking&precision=millisecond`:

```
pir,node=fire1 motion=1i 1765900000123
tof,node=fire1 mm=734i,valid=1i,period_ms=100i 1765900000180
cmd,node=fire1 id=17i,period_ms=100i 1765900000125
ack,node=fire1 id=17i,period_ms=100i 1765900000160
status,node=fire1 online=1i 1765900000100
```

Each message is stamped when it reaches the gateway. The gateway sets its
clock from the `date` header of InfluxDB's `/health` answer (the laptop's
clock), so no internet access is needed. Messages wait in a 64-entry queue
for the next write; while the uplink is down nothing is queued.

## Code structure

```
sensor-node/        Zephyr app for the M5Stack FIRE (Apache-2.0)
gateway/            Zephyr app for the XIAO ESP32S3 (GPL-3.0-or-later, links wolfMQTT)
sensors-test/       minimal PIR + ToF test app used to check the sensors first
infra/              docker-compose for InfluxDB + Grafana, Grafana dashboard
docs/               setup and run guides, pictures
sbom/               SPDX SBOMs of both release builds
sbom.sh             regenerates sbom/
```

### sensor-node/src

| File | What it does |
|---|---|
| `main.c` | Starts the sensors, joins the gateway's Wi-Fi and rejoins when it drops |
| `pir.c` | GPIO interrupt → work item re-reads the pin → `pir_chan`; heartbeat every 5 s |
| `tof.c` | `k_timer` gives a semaphore, the ToF thread reads the sensor over I2C → `tof_chan` |
| `rate_sm.c` | SMF `NORMAL_RATE` / `MODIFIED_RATE`. A command on `rate_cmd_chan` sets the ToF period, publishes the ack on `rate_ack_chan` and the state on `rate_state_chan` |
| `mqtt_node.c` | MQTT thread: connect, subscribe to the command topic, publish status and the sensor / ack channels, parse commands into `rate_cmd_chan`; reconnects |
| `sensors.h`, `rate.h` | zbus messages and channels |

### gateway/src

| File | What it does |
|---|---|
| `main.c` | Brings up the AP, the STA and the broker; runs the broker loop on the main thread |
| `wifi.c` | AP (+ DHCP server) and STA setup |
| `broker_net.c`, `client_net.c` | Zephyr socket glue for the wolfMQTT broker and client |
| `local_client.c` | wolfMQTT client thread connected to the broker on localhost: parses node messages into `pir_chan`, `tof_chan`, `ack_chan`, `status_chan`; sends `cmd_chan` as commands |
| `control.c` | zbus listener with the PIR → ToF logic: motion → 100 ms, hold timer → 5000 ms, ack timeout + retries, resync on status |
| `uplink.c` | Forwards every channel to a queue, SMF thread `DISCONNECTED → CONNECTING → CONNECTED` driven by `net_mgmt` events, clock from InfluxDB's `date` header, batched HTTP writes to InfluxDB; `uplink` shell commands |
| `led.c` | Shows the uplink state: off / blinking / on |
| `user_settings.h` | wolfMQTT build options (broker, static memory) |

### Configuration

- **Kconfig:** periods, hold time, retries, node ID, addresses
- **Devicetree overlays:** pins, ToF sensor, the gateway's AP interface
- **Settings in flash:** Wi-Fi credentials and the InfluxDB token, set over the shell

## Build and run

Needs Zephyr 4.4 (west workspace + SDK). The gateway also needs wolfMQTT in
`gateway/deps/wolfmqtt` (CMake prints the `git clone` command if it's missing).

```sh
# development builds
west build -b xiao_esp32s3/esp32s3/procpu -d build/gateway gateway
west build -b m5stack_fire/esp32/procpu   -d build/node    sensor-node

# release builds
west build -b xiao_esp32s3/esp32s3/procpu -d build/gateway-release gateway     -- -DFILE_SUFFIX=release
west build -b m5stack_fire/esp32/procpu   -d build/node-release    sensor-node -- -DFILE_SUFFIX=release

west flash -d build/gateway
west flash -d build/node
```

**Laptop.** In `infra/`, copy `.env.example` to `.env`, set the Grafana
password and run `docker compose up -d`. Create an admin token, the database
`tracking` and a token for the gateway:

```sh
docker exec -it influxdb influxdb3 create token --admin
docker exec -e INFLUXDB3_AUTH_TOKEN=<admin token> influxdb influxdb3 create database tracking
docker exec -e INFLUXDB3_AUTH_TOKEN=<admin token> influxdb influxdb3 create token --admin --name gateway --expiry 1y
```

In Grafana add an InfluxDB data source (InfluxDB Enterprise 3.x, SQL,
`http://influxdb:8181`, database `tracking`, admin token), then import
`infra/grafana-dashboard.json` (Dashboards → New → Import). Turn on the
Windows hotspot on **2.4 GHz** and allow ports 3000 and 8181 through the
firewall.

**Provisioning** (development build, stored in flash, kept by the release build):

```
gateway:~$ wifi cred add -s "<hotspot>" -k 1 -p "<password>"
gateway:~$ uplink token <gateway token>
node:~$    wifi cred add -s fit-iot-gateway -k 0
```

Reset both boards. The gateway's LED shows the uplink: off = DISCONNECTED,
blinking = CONNECTING, on = CONNECTED. `uplink show` prints the state and
counters.

## Test scenarios

Run on the development builds with both consoles open. The MQTT checks use a
laptop joined to `fit-iot-gateway`.

| # | Checks | Steps | Expected result |
|---|---|---|---|
| 1 | sensors alone | Flash `sensors-test`, wave at the PIR, move a hand in front of the ToF | PIR prints 1 / 0, the ToF distance follows the hand (± a few cm up to ~1.2 m) |
| 2 | readings over MQTT | `mosquitto_sub -h 192.168.4.1 -t 'tracking/#' -v` | `tracking/fire1/pir {"motion":0}` every 5 s, `tracking/fire1/tof {...,"period_ms":5000}` every 5 s; distances match a ruler |
| 3 | command and ack | `mosquitto_pub -h 192.168.4.1 -q 1 -t tracking/fire1/cmd/tof_period -m '{"id":99,"period_ms":1000}'` | node logs `Command 99: period 1000 ms`, `-> MODIFIED_RATE`; `tracking/fire1/ack/tof_period {"id":99,"period_ms":1000,"state":"MODIFIED"}`; ToF messages every second |
| 4 | motion changes the rate | Wave at the PIR, then leave | gateway: `Motion`, `Command N: period 100 ms`, `Node confirmed command N`; the ToF runs at 10 Hz. About 7 s after the last motion (2 s PIR + 5 s hold): `No motion for 5 s`, back to 5000 ms, confirmed again |
| 5 | command retries | Switch the node off, fake a motion: `mosquitto_pub -h 192.168.4.1 -t tracking/fire1/pir -m '{"motion":1}'` | gateway sends `Command N`, resends it 3 times (every 3 s, `(retry)`), then `No ack for command N after 3 retries` |
| 6 | data in Grafana | Open the *Tracking* dashboard, wave a few times | PIR goes to "motion", the ToF points get dense at the same time, requested / confirmed period steps 5000 → 100 → 5000 |
| 7 | uplink down | Turn the hotspot off, wave; turn it back on | `Uplink DISCONNECTED`, LED off, waving still switches the node's rate (scenario 4). Hotspot on: LED blinks, `Uplink CONNECTED`, data in Grafana again |
| 8 | node restart | Reset the node | gateway logs `Node offline` (last will, within ~15 s), then `Node online, period 5000 ms` |
| 9 | gateway restart | Wave, reset the gateway while the node is at 100 ms, then stay still | node reconnects and reports `period 100 ms`; gateway logs `Resync: node runs 100 ms, should run 5000 ms` and switches it back |
| 10 | release build | Flash the release builds | no shell, only warnings / errors in the log, scenarios 4 and 7 still work |

## License and credits

- `gateway/` is licensed under [GPL-3.0-or-later](gateway/LICENSE), because it
  links [wolfMQTT](https://github.com/wolfSSL/wolfMQTT).
- `infra/docker-compose.yml` comes from the
  [course guide](https://gitlab.fit.cvut.cz/bi-iot1/docker-file-for-grafana-and-influxdb)
  and isn't covered by the licenses here.
- Everything else is licensed under [Apache-2.0](LICENSE).

The gateway started from the `17-gateway` example in
[zephyr-m5-fit](https://github.com/lenkakt/zephyr-m5-fit) (Copyright 2026
Lenka Koskova Triskova). The node's Wi-Fi and MQTT code is based on the
`07-wifi` and `15-mqtt` examples there. Both were modified for this project.
