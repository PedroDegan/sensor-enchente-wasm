import paho.mqtt.client as mqtt
import time, json, csv, os

BROKER    = "localhost"
ESP_TOPIC = "ic/esp32/#"
FOG_TOPIC = "ic/fog/processed"
DEVICE_ID = "RaspberryPi-Fog1"
LOG_FILE  = "dados_umidade.csv"
WASM_FILE = "guest.wasm"

# ============================================================
# Lógica nativa — espelho exato do guest.c
# ============================================================
def native_process(raw, seco, molhado, limiar):
    _range = max(seco - molhado, 1)
    pct = max(0, min(100, 100 - ((raw - molhado) * 100 // _range)))
    irrigar = 1 if raw > limiar else 0
    return (irrigar << 8) | (pct & 0xFF)

# ============================================================
# WASM setup — falha graciosamente se guest.wasm não existir
# ============================================================
USE_WASM = False
wasm_process = None
store = None

try:
    from wasmtime import Store, Engine, Linker, Module, FuncType, ValType, Func
    if not os.path.exists(WASM_FILE):
        raise FileNotFoundError(f"{WASM_FILE} não encontrado")

    engine   = Engine()
    linker   = Linker(engine)
    store    = Store(engine)
    log_type     = FuncType([ValType.i32()], [])
    log_int_type = FuncType([ValType.i32()], [])
    linker.define(store, "env", "wasm_log", Func(store, log_type,     lambda p: None))
    linker.define(store, "env", "log_int",  Func(store, log_int_type, lambda v: print(f"[WASM] {v}%")))
    module       = Module.from_file(engine, WASM_FILE)
    instance     = linker.instantiate(store, module)
    wasm_process = instance.exports(store)["process"]
    USE_WASM     = True
    print(f"[INFO] WASM carregado: {WASM_FILE}")
except Exception as e:
    print(f"[WARN] WASM indisponível, usando nativo: {e}")

# ============================================================
# CSV
# ============================================================
def save_to_csv(data_dict):
    file_exists = os.path.isfile(LOG_FILE)
    with open(LOG_FILE, 'a', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=data_dict.keys())
        if not file_exists:
            writer.writeheader()
        writer.writerow(data_dict)

# ============================================================
# MQTT callbacks
# ============================================================
def on_connect(client, userdata, flags, rc):
    print("Connected:", rc)
    client.subscribe(ESP_TOPIC)

def on_message(client, userdata, msg):
    try:
        payload = msg.payload.decode()
        if not payload.startswith("{"):
            print(f"ESP32 INFO: {payload}")
            return

        data = json.loads(payload)
        if "raw" not in data:
            return

        raw     = data["raw"]
        seco    = data.get("seco",    2600)
        molhado = data.get("molhado", 1100)
        limiar  = data.get("limiar",  1700)

        # WASM timing (só se disponível)
        if USE_WASM:
            t0 = time.perf_counter()
            result_packed = wasm_process(store, raw, seco, molhado, limiar)
            t_wasm = (time.perf_counter() - t0) * 1000
        else:
            t_wasm = 0.0
            result_packed = native_process(raw, seco, molhado, limiar)

        # Native timing (sempre, para benchmark)
        t0 = time.perf_counter()
        _ = native_process(raw, seco, molhado, limiar)
        t_native = (time.perf_counter() - t0) * 1000

        print(f"{'WASM' if USE_WASM else 'Nativo'}: {t_wasm if USE_WASM else t_native:.4f}ms | Native ref: {t_native:.4f}ms")

        pct     = result_packed & 0xFF
        irrigar = (result_packed >> 8) & 0x1

        result = {
            "timestamp":   time.strftime('%Y-%m-%d %H:%M:%S'),
            "device":      DEVICE_ID,
            "mode":        "wasm" if USE_WASM else "native",
            "raw":         raw,
            "pct":         pct,
            "irrigar":     irrigar,
            "t_wasm_ms":   round(t_wasm, 4),
            "t_native_ms": round(t_native, 4),
        }
        save_to_csv(result)
        client.publish(FOG_TOPIC, json.dumps(result))
        print(f"Processed: raw={raw} pct={pct}% irrigar={irrigar}")

    except Exception as e:
        print(f"Error: {e}")

# ============================================================
# MQTT client
# ============================================================
client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION1)
client.on_connect = on_connect
client.on_message = on_message
client.connect(BROKER, 1883, 60)
client.loop_forever()
