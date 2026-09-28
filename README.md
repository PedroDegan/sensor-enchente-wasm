# WebAssembly Across the Computational Continuum
## Distributed WASM Execution on ESP32, Raspberry Pi, and Server

![ESP32](https://img.shields.io/badge/ESP32-IoT-red)
![WebAssembly](https://img.shields.io/badge/WebAssembly-WASM-blue)
![WAMR](https://img.shields.io/badge/WAMR-2.4.0-green)
![Wasmtime](https://img.shields.io/badge/Wasmtime-Python%20host-blueviolet)
![MQTT](https://img.shields.io/badge/MQTT-Protocol-purple)
![Deep Sleep](https://img.shields.io/badge/ESP32-Deep%20Sleep-lightgrey)
![Research](https://img.shields.io/badge/Research-Computational%20Continuum-black)

---

## 📌 Project Overview

This project investigates **WebAssembly (WASM) as a unified execution layer across the Computational Continuum (Edge–Fog–Cloud)**.

The **same `guest.wasm` binary** (617 bytes, compiled once from C) runs on:

| Layer | Node | Runtime | Role |
|---|---|---|---|
| Edge | ESP32 (Xtensa) | WAMR 2.4.0 (interpreter) | Reads soil sensor, decides irrigation, publishes telemetry |
| Fog | Raspberry Pi (ARM64) | Wasmtime (Python) | MQTT broker + re-processes every sample, logs CSV, forwards result |
| Cloud | Laptop/Server (x86_64) | Wasmtime (Python, Streamlit) | Dashboard, remote calibration, WASM vs native timing |

This repository is part of a **Scientific Initiation research project (UFABC)** on secure embedded execution, lightweight virtualization, WebAssembly portability and the computational continuum (IoTinuum).

**Research hypothesis:** WebAssembly can act as a lightweight, secure and portable execution layer that unifies distributed IoT application logic across Edge, Fog and Cloud.

---

## 🧱 Final Architecture

```mermaid
flowchart LR
  subgraph Edge["Edge — ESP32 (WAMR)"]
    S["Soil sensor ADC"] --> G1["guest.wasm<br/>process()"]
    G1 --> R["Relay / LEDs"]
  end
  subgraph Fog["Fog — Raspberry Pi"]
    B[("Mosquitto broker")]
    H["host_pi.py<br/>Wasmtime + CSV"]
  end
  subgraph Cloud["Cloud — Laptop"]
    D["cloud_dash.py<br/>Streamlit + Wasmtime"]
  end
  G1 -- "ic/esp32/data" --> B
  B -- "ic/esp32/#" --> H
  H -- "ic/fog/processed" --> B
  B -- "ic/esp32/data" --> D
  D -- "ic/esp32/config" --> B
  B -- "ic/esp32/config (on wake)" --> G1
```

### MQTT topics

| Topic | Publisher → Subscriber | Payload |
|---|---|---|
| `ic/esp32/data` | ESP32 → Fog, Cloud | JSON telemetry (schema below) |
| `ic/esp32/status` | ESP32 → Fog | plain text: `irrigando`, `rega finalizada`, `solo ok` |
| `ic/esp32/config` | Cloud → ESP32 | `{"seco":2600,"molhado":1100,"limiar":1700}` |
| `ic/fog/processed` | Fog → (any) | JSON result of the Fog re-processing |

> Today the Cloud dashboard subscribes **directly** to `ic/esp32/data`; it does not yet consume `ic/fog/processed`. Both Fog and Cloud independently run the same WASM on the same sample, which is what enables the per-layer comparison.

### `ic/esp32/data` payload

```json
{
  "raw": 1834, "pct": 67, "irrigar": 1,
  "seco": 2600, "molhado": 1100, "limiar": 1700,
  "ciclo": 12,
  "t_boot_wifi_ms": 2310.4,
  "t_wasm_ms": 0.3120
}
```

| Field | Meaning |
|---|---|
| `raw` | Averaged ADC reading (16 samples, 12-bit, 12 dB attenuation) |
| `pct`, `irrigar` | Unpacked result of `process()` |
| `seco`, `molhado`, `limiar` | Calibration used for this cycle |
| `ciclo` | Wake-up counter (kept in RTC memory; resets on power-on) |
| `t_boot_wifi_ms` | Time from start of `app_main` until an IP address was obtained |
| `t_wasm_ms` | Time spent inside `wasm_runtime_call_wasm` only (excludes runtime init) |

### The WASM guest ABI

```
import  env.log_int(i32)                        // host prints a humidity bar
export  process(raw, seco, molhado, limiar) -> i32
        bits 0..7 = humidity %   |   bit 8 = irrigate flag
```

Logic (mirrored by `native_process()` in the Python hosts):

```
range   = max(seco - molhado, 1)
pct     = clamp(100 - (raw - molhado) * 100 / range, 0, 100)
irrigar = raw > limiar
return (irrigar << 8) | pct
```

---

## 🔋 Final Concepts (what changed in the final version)

The first prototype ran a permanent control loop (`vTaskDelay` 3 s, Wi-Fi and MQTT always on). The **final ESP32 firmware is duty-cycled with deep sleep**.

### One wake-up = one complete cycle

1. `app_main` starts, increments `rtc_ciclo`, records `t_boot_start`.
2. Initialise ADC/GPIO, connect Wi-Fi (15 s timeout, with backup network).
3. Resolve the broker via mDNS (`raspberrypi.local`, fallback to a fixed IP), connect MQTT (5 s timeout) and subscribe to `ic/esp32/config`.
4. Start a **pthread** (WAMR requirement) that: initialises the WAMR runtime, loads and instantiates `guest.wasm`, reads the sensor, calls `process()`, publishes telemetry, drives relay/LEDs, then **tears the runtime down completely**.
5. `esp_deep_sleep_start()` for `DEEP_SLEEP_US` (default **10 min**). On wake, the chip reboots and runs `app_main` again.

If Wi-Fi or MQTT time out, the node skips publishing and goes back to sleep, so a network outage never drains the battery.

### Differences between the two firmware versions

| Aspect | Continuous version | Final (deep sleep) version |
|---|---|---|
| Control flow | Infinite loop inside `iwasm_main` | One cycle per wake-up, then sleep |
| Calibration storage | `volatile int g_*` in RAM | `RTC_DATA_ATTR` (survives deep sleep; reset on power-on) |
| Wi-Fi / MQTT | Fire-and-forget; publish possible before connected | Blocking waits via FreeRTOS event groups with timeouts |
| WAMR lifetime | Initialised once, lives forever | Initialised and destroyed every cycle |
| Benchmarking | None on device | `esp_timer` timestamps: Wi-Fi ready, WASM call, MQTT publish |
| Payload | `raw, pct, irrigar, seco, molhado, limiar` | + `ciclo`, `t_boot_wifi_ms`, `t_wasm_ms` |
| Status messages | QoS 1 | QoS 0 |
| Remote calibration | Applied immediately | Applied when the node is awake (see limitations) |
| Failure handling | Retry loop | Timeouts → sleep |

### Dashboard / Fog evolution

`cloud_dash.py` gained CSV logging (`dados_cloud.csv`) and per-message timing (`t_wasm` vs `t_native`); `host_pi.py` logs the same comparison to `dados_umidade.csv`. Note that these Python timings include interpreter/binding overhead and are **not directly comparable** with the on-device `t_wasm_ms`.

---

## 🔌 Hardware

| Item | Notes |
|---|---|
| ESP32 DevKit (Xtensa) | Any ESP32 with ADC1 |
| Analog soil-moisture sensor | Output → `ADC_CHANNEL_4` (**GPIO32** on ESP32) |
| Relay module | Signal → GPIO 23 (water pump / valve on the relay side) |
| RGB LED (or 3 LEDs) | Red → GPIO 18, Green → GPIO 19, Blue → GPIO 21 (with resistors) |
| Raspberry Pi | Runs Mosquitto + `host_pi.py` |
| Laptop/PC | Runs `cloud_dash.py` |

All devices must be on the same LAN.

**Calibration values** (defaults in code): `seco = 2600` (sensor in air), `molhado = 1100` (sensor in water), `limiar = 1700` (irrigate when `raw > limiar`; higher ADC = drier). Measure your own sensor and adjust.

---

## 🚀 Reproducing the Project

### 0. Repository layout

```
main.c            ESP32 firmware (ESP-IDF + WAMR), deep sleep version
guest.c           WASM guest source
guest.wasm        Compiled guest (used by Pi and Cloud)
guest.h           guest.wasm as a C array (embedded in the firmware)
host_pi.py        Fog node (Raspberry Pi)
cloud_dash.py     Cloud node (Streamlit dashboard)
requirements.txt  Python dependencies (Pi and laptop)
```

### 1. Build the WASM guest (optional — `guest.wasm` and `guest.h` are already provided)

Requires LLVM/Clang with the `wasm32` target and `xxd`.

```bash
clang --target=wasm32 -O2 -nostdlib \
      -Wl,--no-entry -Wl,--export=process -Wl,--allow-undefined \
      -o guest.wasm guest.c
xxd -i guest.wasm > guest.h      # produces guest_wasm[] and guest_wasm_len
```

The same `guest.wasm` is used by all three layers: `guest.h` for the ESP32, the `.wasm` file for the Pi and the laptop.

### 2. Raspberry Pi — broker and Fog node

```bash
sudo apt update && sudo apt install -y mosquitto mosquitto-clients avahi-daemon python3-pip
```

Mosquitto 2.x only listens on localhost by default. Create `/etc/mosquitto/conf.d/local.conf`:

```
listener 1883
allow_anonymous true
```

```bash
sudo systemctl restart mosquitto
hostname            # should be "raspberrypi" for the ESP32 mDNS lookup
                    # (otherwise change it in mqtt_start() in main.c, or rely on the fixed-IP fallback)
hostname -I         # note the Pi's IP address

pip3 install -r requirements.txt        # use a venv if your OS requires it
python3 host_pi.py                      # needs guest.wasm in the same folder
```

Expected output: `[INFO] WASM carregado: guest.wasm`, then `Processed: raw=... pct=...% irrigar=...` for every ESP32 message. Without `guest.wasm` it falls back to native Python automatically.

### 3. ESP32 firmware

**Prerequisites:** ESP-IDF 5.x (the code uses `adc_oneshot`, the `.broker.address.uri` MQTT config and `ADC_ATTEN_DB_12`, so use a recent 5.x release — v5.2 or newer recommended), the WAMR 2.4.0 sources added as an ESP-IDF component, and the `mdns` component.

<!-- TODO (author): confirm the exact ESP-IDF version used and document how WAMR is added
     (e.g. component folder layout / CMakeLists.txt / sdkconfig.defaults), then paste it here. -->

1. Copy `main.c` and `guest.h` into your ESP-IDF project's `main/` folder.
2. **Set your network** in `main.c`: `WIFI_SSID_1/PASS_1`, optional backup `WIFI_SSID_2/PASS_2`, and the fallback broker IP (`MQTT_BROKER_URI` and the `sprintf` fallback in `mqtt_start()`) = the Pi's IP. **Never commit real credentials** (see Security).
3. Make sure the project enables pthread support and provides enough stack (the WASM cycle runs in an 8 KB pthread; WAMR gets 8 KB stack + 8 KB heap for the guest).
4. Build and flash:

```bash
idf.py set-target esp32
idf.py build flash monitor
```

Expected log per wake-up:

```
=== Ciclo 1 | wakeup ===
WIFI: Conectado! t_wifi=2310.4 ms
MQTT: Conectado e inscrito em ic/esp32/config
SENSOR: Raw ADC: 1834
WASM_LOG: Umidade = [67%] [#############-------]
WAMR_IRRIGADOR: WASM → pct=67% irrigar=1
MQTT: Publicado (0.42 ms): {...}
=== Ciclo 1 concluído — dormindo por 10 min ===
```

> To watch the system without waiting 10 minutes, temporarily lower `DEEP_SLEEP_US` at the top of `main.c` (e.g. `30ULL * 1000000`).

### 4. Cloud dashboard

On the laptop:

```bash
pip install -r requirements.txt
```

Edit `BROKER_IP` in `cloud_dash.py` to the Pi's IP, keep `guest.wasm` in the same folder, then:

```bash
streamlit run cloud_dash.py
```

The header shows **Modo: WASM (wasmtime)** when the module loaded, or a warning and native mode otherwise.

### 5. Verify end to end

```bash
# from any machine, watch all traffic
mosquitto_sub -h <PI_IP> -t "ic/#" -v

# simulate a calibration update
mosquitto_pub -h <PI_IP> -t ic/esp32/config -q 1 -r \
  -m '{"seco":2600,"molhado":1100,"limiar":1700}'
```

You should see telemetry on `ic/esp32/data`, the Fog result on `ic/fog/processed`, rows appended to `dados_umidade.csv` (Pi) and `dados_cloud.csv` (laptop), and the chart updating in the dashboard.

To validate **portability**, send the same `raw/seco/molhado/limiar` to the ESP32 (via the payload it prints), the Pi and the laptop: `pct` and `irrigar` must be identical everywhere.

---

## ⚠️ Known Limitations and Troubleshooting

- **Remote calibration with deep sleep.** The ESP32 only receives `ic/esp32/config` during its short awake window. A message published while it sleeps is lost unless it is **retained**. Publish calibration with `retain=True` and QoS 1 (as in the `mosquitto_pub -r` example above). In `cloud_dash.py` this means `publish("ic/esp32/config", payload, qos=1, retain=True)`. The value is stored in RTC memory and applies from that wake-up or the next, not "instantly".
- **RTC calibration is lost on power-off/reset** and falls back to the compile-time defaults. A retained config message restores it on the next boot.
- **`t_wasm_ms` excludes runtime start-up** (init, load, instantiate), which is repeated every cycle and is a significant cost of the deep-sleep design. It is not currently measured.
- **MQTT publish timing** is logged on the device but not added to the payload; `esp_mqtt_client_publish` only enqueues the message, so it does not measure delivery latency.
- **Fog vs Cloud path.** Fog forwards to `ic/fog/processed`, but the Cloud subscribes to `ic/esp32/data`. Smoothing (EMA/moving average) and anomaly detection are planned, not implemented.
- **Relay during sleep.** GPIO levels are not guaranteed to be held in deep sleep. Consider `gpio_hold_en()` / `gpio_deep_sleep_hold_en()` on the relay pin if your relay board can glitch.
- **Nothing on the ESP32 connects?** Check that Mosquitto listens on `0.0.0.0` (config above), that Pi and ESP32 are on the same subnet, and that the fallback IP is correct.
- **`paho-mqtt` errors about `CallbackAPIVersion`** mean you have paho 1.x; install `paho-mqtt>=2.0`.

---

## 🔐 Security Model

- WASM sandbox enforces linear-memory isolation for the guest.
- The guest only reaches the outside world through the imported `env.log_int` host function; sensor, actuator and network access stay in the host.
- **Credentials:** `main.c` contains Wi-Fi SSID/password macros. Do not publish real ones. Move them to `menuconfig` (Kconfig) or an ignored `secrets.h`, and rotate any password that was ever committed to git history.
- The MQTT broker currently allows anonymous, unencrypted connections (lab setup). TLS and authentication are future work.

---

## 🧪 Experimental Focus

Deployment strategies evaluated: WASM only on Edge; Edge + Fog; Edge + Fog + Cloud; Native Fog/Cloud + WASM Edge; fully native baseline.

Metrics: end-to-end latency, memory per node, **energy consumption of the Edge in continuous vs deep-sleep mode**, sandbox overhead, portability constraints, isolation guarantees.

---

## 🌱 Current Implementation Status

- [x] WASM edge execution on ESP32 via WAMR
- [x] Same `.wasm` binary on ESP32 (Xtensa), Raspberry Pi (ARM64) and laptop (x86_64)
- [x] Bi-directional MQTT pipeline (`ic/esp32/data`, `ic/esp32/config`)
- [x] Fog node running the WASM guest with native comparison and CSV logging
- [x] Cloud dashboard with WASM vs native timing and CSV logging
- [x] File-buffered bridge between the MQTT thread and the Streamlit UI
- [x] **Deep-sleep duty cycle with RTC-persisted calibration and on-device benchmark timestamps**

## 🚀 Next Steps

- Retained/QoS-1 calibration flow and delivery-latency measurement
- Measure WASM start-up cost per cycle
- Consume `ic/fog/processed` in the Cloud and implement Fog filtering (EMA / anomaly detection)
- TLS + authentication for MQTT
- Energy measurements: continuous vs deep sleep
- C vs Rust WASM comparison
- Document benchmark results

---

## 🧑‍💻 Author

Pedro Henrique Silva Degan
Scientific Initiation — UFABC
Embedded Systems & Distributed Execution Research
