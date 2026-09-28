import streamlit as st
import pandas as pd
import json, os
import paho.mqtt.client as mqtt
import time, csv
from streamlit_autorefresh import st_autorefresh

WASM_FILE   = "guest.wasm"
BROKER_IP   = "172.20.10.4"
TOPIC       = "ic/esp32/data"
BUFFER_FILE = "mqtt_temp_data.json"
LOG_FILE = "dados_cloud.csv"

st.set_page_config(page_title="UFABC IC - Cloud Node", layout="wide")
st_autorefresh(interval=1000, key="cloud_node_refresh")

if 'history' not in st.session_state:
    st.session_state.history = pd.DataFrame(
        columns=['timestamp', 'raw', 'pct', 'irrigar', 't_wasm', 't_native'])

# ============================================================
# Lógica nativa — espelho exato do guest.c
# ============================================================
def native_process(raw, seco, molhado, limiar):
    _range = max(seco - molhado, 1)
    pct = max(0, min(100, 100 - ((raw - molhado) * 100 // _range)))
    irrigar = 1 if raw > limiar else 0
    return (irrigar << 8) | (pct & 0xFF)

# ============================================================
# WASM setup
# ============================================================
@st.cache_resource
def load_wasm():
    try:
        from wasmtime import Store, Engine, Linker, Module, FuncType, ValType, Func
        if not os.path.exists(WASM_FILE):
            raise FileNotFoundError(f"{WASM_FILE} não encontrado")

        engine  = Engine()
        store   = Store(engine)
        linker  = Linker(engine)
        log_type     = FuncType([ValType.i32()], [])
        log_int_type = FuncType([ValType.i32()], [])
        linker.define(store, "env", "wasm_log", Func(store, log_type,     lambda p: None))
        linker.define(store, "env", "log_int",  Func(store, log_int_type, lambda v: None))
        module   = Module.from_file(engine, WASM_FILE)
        instance = linker.instantiate(store, module)
        return store, instance.exports(store)["process"], True
    except Exception as e:
        return None, None, False

store, wasm_process, USE_WASM = load_wasm()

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
# MQTT
# ============================================================
def on_message(client, userdata, msg):
    try:
        with open(BUFFER_FILE, "w") as f:
            f.write(msg.payload.decode())
    except:
        pass

if 'mqtt_client' not in st.session_state:
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    client.on_message = on_message
    try:
        client.connect(BROKER_IP, 1883, 60)
        client.subscribe(TOPIC)
        client.loop_start()
        st.session_state.mqtt_client = client
    except Exception as e:
        st.error(f"Erro MQTT: {e}")

# ============================================================
# UI
# ============================================================
mode_label = "WASM (wasmtime)" if USE_WASM else "Nativo (Python)"
st.title("Cloud Execution Node")
st.markdown(f"**Status:** Conectado a `{BROKER_IP}` | **Modo:** {mode_label}")

if not USE_WASM:
    st.warning("guest.wasm não encontrado — rodando em modo nativo.")

st.sidebar.header("Calibração Remota")
s_seco    = st.sidebar.slider("ADC Ar (Seco)",        2000, 4000, 2600)
s_molhado = st.sidebar.slider("ADC Água (Molhado)",    500, 2000, 1100)
s_limiar  = st.sidebar.slider("Limiar de Irrigação",  1000, 3000, 1700)

if st.sidebar.button("Enviar Configuração"):
    st.session_state.mqtt_client.publish(
        "ic/esp32/config",
        json.dumps({"seco": s_seco, "molhado": s_molhado, "limiar": s_limiar}))
    st.sidebar.success("Enviado!")

# ============================================================
# Processamento
# ============================================================
if os.path.exists(BUFFER_FILE):
    try:
        with open(BUFFER_FILE, "r") as f:
            payload = json.load(f)
        os.remove(BUFFER_FILE)

        raw     = payload.get("raw",     0)
        seco    = payload.get("seco",    s_seco)
        molhado = payload.get("molhado", s_molhado)
        limiar  = payload.get("limiar",  s_limiar)

        if USE_WASM:
            t0 = time.perf_counter()            
            result_packed = wasm_process(store, raw, seco, molhado, limiar)
            t_wasm = (time.perf_counter() - t0) * 1000
        else:
            t_wasm = 0.0
            result_packed = native_process(raw, seco, molhado, limiar)

        t0 = time.perf_counter()
        _ = native_process(raw, seco, molhado, limiar)
        t_native = (time.perf_counter() - t0) * 1000

        

        pct     = result_packed & 0xFF
        irrigar = (result_packed >> 8) & 0x1

        new_df = pd.DataFrame([{
            'timestamp': pd.Timestamp.now(),
            'raw':       raw,
            'pct':       pct,
            'irrigar':   irrigar,
            't_wasm':    t_wasm,
            't_native':  t_native,
        }])
        st.session_state.history = pd.concat(
            [st.session_state.history, new_df], ignore_index=True).tail(50)
        result = {
            'timestamp': pd.Timestamp.now(),
            'raw':       raw,
            'pct':       pct,
            'irrigar':   irrigar,
            't_wasm':    t_wasm,
            't_native':  t_native,
        }
        save_to_csv(result)
    except:
        pass

# ============================================================
# Visualização
# ============================================================
if not st.session_state.history.empty:
    df   = st.session_state.history
    last = df.iloc[-1]

    col1, col2, col3, col4, col5 = st.columns(5)
    col1.metric("ADC Bruto", f"{int(last['raw'])}")
    col2.metric("Umidade",   f"{int(last['pct'])}%")
    col3.metric("Irrigando", "Sim" if last['irrigar'] else "Não")
    col4.metric("Time WASM", f"{last['t_wasm']:.4f}")
    col5.metric("Time Native", f"{last['t_native']:.4f}")

    st.subheader("Monitoramento")
    st.line_chart(df.set_index('timestamp')[['raw', 'pct']])
else:
    st.info("Aguardando mensagens em ic/esp32/data...")

st.divider()
st.caption("Federal University of ABC - Scientific Initiation")
