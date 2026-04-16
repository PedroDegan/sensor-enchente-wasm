// main.c — Host ESP-IDF
// O loop de controle, leitura de sensor, atuação e MQTT ficam aqui.
// O WASM guest é chamado como uma função pura de processamento.

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "wasm_export.h"
#include "bh_platform.h"
#include "guest.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"

#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "mqtt_client.h"
#include "mdns.h"

#include "cJSON.h"

// ============================================================
// CONFIG WIFI
// ============================================================
#define WIFI_SSID_1  "Iphone de Pedroi"
#define WIFI_PASS_1  "12345678"
#define WIFI_SSID_2  "Preguica"
#define WIFI_PASS_2  "$GuiGiPe14"

static int s_retry_num = 0;
static bool usando_backup = false;

// ============================================================
// CONFIG MQTT
// ============================================================
#define MQTT_BROKER_URI "mqtt://192.168.0.122"
static esp_mqtt_client_handle_t mqtt_client = NULL;

// ============================================================
// PINOS E ADC
// ============================================================
#define MOISTURE_ADC_CHAN ADC_CHANNEL_4
#define RELAY_GPIO        23
#define LED_RED           18
#define LED_GREEN         19
#define LED_BLUE          21

static adc_oneshot_unit_handle_t adc1_handle = NULL;
#define LOG_TAG "WAMR_IRRIGADOR"

// ============================================================
// CALIBRAÇÃO (atualizável via MQTT)
// ============================================================
volatile int g_adc_seco    = 2600;
volatile int g_adc_molhado = 1100;
volatile int g_limiar_seco = 1700;

// ============================================================
// WIFI
// ============================================================
static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry_num < 5) {
            esp_wifi_connect();
            s_retry_num++;
        } else if (!usando_backup) {
            ESP_LOGW("WIFI", "Rede principal falhou, tentando backup...");
            wifi_config_t cfg = { .sta = { .ssid = WIFI_SSID_2, .password = WIFI_PASS_2 } };
            esp_wifi_set_config(WIFI_IF_STA, &cfg);
            usando_backup = true;
            s_retry_num = 0;
            esp_wifi_connect();
        } else {
            ESP_LOGE("WIFI", "Ambas as redes falharam.");
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        s_retry_num = 0;
        ESP_LOGI("WIFI", "Conectado!");
    }
}

static void wifi_init(void) {
    nvs_flash_init();
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL);
    wifi_config_t wifi_config = { .sta = { .ssid = WIFI_SSID_1, .password = WIFI_PASS_1 } };
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_start();
}

// ============================================================
// MQTT
// ============================================================
static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                                int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            esp_mqtt_client_subscribe(mqtt_client, "ic/esp32/config", 1);
            ESP_LOGI("MQTT", "Inscrito em ic/esp32/config");
            break;

        case MQTT_EVENT_DATA:
            if (strncmp(event->topic, "ic/esp32/config", event->topic_len) == 0) {
                cJSON *json = cJSON_ParseWithLength(event->data, event->data_len);
                if (json) {
                    cJSON *seco    = cJSON_GetObjectItem(json, "seco");
                    cJSON *molhado = cJSON_GetObjectItem(json, "molhado");
                    cJSON *limiar  = cJSON_GetObjectItem(json, "limiar");
                    if (seco)    g_adc_seco    = seco->valueint;
                    if (molhado) g_adc_molhado = molhado->valueint;
                    if (limiar)  g_limiar_seco = limiar->valueint;
                    ESP_LOGW("CONFIG", "Atualizado: seco=%d molhado=%d limiar=%d",
                             g_adc_seco, g_adc_molhado, g_limiar_seco);
                    cJSON_Delete(json);
                }
            }
            break;
        default: break;
    }
}

static void mqtt_start(void) {
    esp_err_t err = mdns_init();
    if (err) {
        ESP_LOGE("mDNS", "Falha: %d", err);
        return;
    }

    struct esp_ip4_addr addr = { .addr = 0 };
    int timeout = 0;
    while (addr.addr == 0 && timeout < 10) {
        mdns_query_a("raspberrypi", 2000, &addr);
        if (addr.addr == 0) vTaskDelay(pdMS_TO_TICKS(1000));
        timeout++;
    }

    char broker_uri[64];
    if (addr.addr != 0) {
        sprintf(broker_uri, "mqtt://" IPSTR, IP2STR(&addr));
        ESP_LOGI("mDNS", "Broker: %s", broker_uri);
    } else {
        sprintf(broker_uri, "mqtt://192.168.0.122");
        ESP_LOGW("mDNS", "Fallback para IP fixo.");
    }

    esp_mqtt_client_config_t mqtt_cfg = { .broker.address.uri = broker_uri };
    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
}

// ============================================================
// HOST FUNCTIONS expostas ao WASM
// (apenas log — sensor, atuação e MQTT ficam no host)
// ============================================================
static void host_log_int(wasm_exec_env_t exec_env, int32_t value) {
    char bar[21];
    int filled = value / 5;
    for (int i = 0; i < 20; i++) bar[i] = (i < filled) ? '#' : '-';
    bar[20] = '\0';
    ESP_LOGI("WASM_LOG", "Umidade = [%d%%] [%s]", value, bar);
}

static void host_print(wasm_exec_env_t exec_env, uint32_t msg_offset) {
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(exec_env);
    if (!wasm_runtime_validate_app_str_addr(inst, msg_offset)) return;
    const char *msg = wasm_runtime_addr_app_to_native(inst, msg_offset);
    ESP_LOGI("WASM_LOG", "%s", msg);
}

static NativeSymbol native_symbols[] = {
    { "wasm_log", host_print,   "(i)",  NULL },
    { "log_int",  host_log_int, "(i)",  NULL },
};

// ============================================================
// HARDWARE
// ============================================================
static void init_hardware(void) {
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << RELAY_GPIO) | (1ULL << LED_RED) |
                        (1ULL << LED_GREEN)  | (1ULL << LED_BLUE),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io_conf);

    adc_oneshot_unit_init_cfg_t init_config = { .unit_id = ADC_UNIT_1 };
    adc_oneshot_new_unit(&init_config, &adc1_handle);
    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_BITWIDTH_12,
        .atten    = ADC_ATTEN_DB_12,
    };
    adc_oneshot_config_channel(adc1_handle, MOISTURE_ADC_CHAN, &config);
}

// Lê sensor com oversampling (16 amostras)
static int read_sensor_raw(void) {
    int sum = 0, raw = 0;
    for (int i = 0; i < 16; i++) {
        adc_oneshot_read(adc1_handle, MOISTURE_ADC_CHAN, &raw);
        sum += raw;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    int result = sum / 16;
    ESP_LOGI("SENSOR", "Raw ADC: %d", result);
    return result;
}

// ============================================================
// IWASM TASK — loop de controle com chamada ao WASM
// ============================================================
void *iwasm_main(void *arg) {

    uint8_t *wasm_buf = os_malloc(guest_wasm_len);
    memcpy(wasm_buf, guest_wasm, guest_wasm_len);

    RuntimeInitArgs init_args;
    memset(&init_args, 0, sizeof(init_args));
    init_args.mem_alloc_type = Alloc_With_Allocator;
    init_args.mem_alloc_option.allocator.malloc_func  = (void *)os_malloc;
    init_args.mem_alloc_option.allocator.realloc_func = (void *)os_realloc;
    init_args.mem_alloc_option.allocator.free_func    = (void *)os_free;

    wasm_runtime_full_init(&init_args);
    wasm_runtime_register_natives("env", native_symbols,
                                  sizeof(native_symbols) / sizeof(NativeSymbol));

    char error_buf[128];
    wasm_module_t module = wasm_runtime_load(wasm_buf, guest_wasm_len,
                                             error_buf, sizeof(error_buf));
    wasm_module_inst_t inst = wasm_runtime_instantiate(module, 8 * 1024, 8 * 1024,
                                                       error_buf, sizeof(error_buf));
    wasm_exec_env_t exec_env = wasm_runtime_create_exec_env(inst, 4 * 1024);

    // Resolve a função exportada pelo guest
    wasm_function_inst_t fn_process = wasm_runtime_lookup_function(inst, "process");
    if (!fn_process) {
        ESP_LOGE(LOG_TAG, "Função 'process' não encontrada no módulo WASM!");
        return NULL;
    }

    ESP_LOGI(LOG_TAG, "WASM runtime pronto. Iniciando loop de controle.");
    //mqtt_publish_str("ic/esp32/status", "Sistema iniciado");

    while (1) {
        // 1. Ler sensor no host
        int raw = read_sensor_raw();

        // 2. Snapshot thread-safe dos parâmetros de calibração
        int seco    = g_adc_seco;
        int molhado = g_adc_molhado;
        int limiar  = g_limiar_seco;

        // 3. Chamar process() no WASM guest
        //    Argumentos: raw_adc, adc_seco, adc_molhado, limiar
        uint32_t wasm_args[4] = {
            (uint32_t)raw,
            (uint32_t)seco,
            (uint32_t)molhado,
            (uint32_t)limiar
        };
        if (!wasm_runtime_call_wasm(exec_env, fn_process, 4, wasm_args)) {
            ESP_LOGE(LOG_TAG, "Erro ao chamar process(): %s",
                     wasm_runtime_get_exception(inst));
            wasm_runtime_clear_exception(inst);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        // 4. Desempacotar resultado
        int result  = (int)wasm_args[0];
        int pct     = result & 0xFF;
        int irrigar = (result >> 8) & 0x1;

        ESP_LOGI(LOG_TAG, "WASM → pct=%d%% irrigar=%d", pct, irrigar);

        // 5. Montar JSON no host com cJSON
        cJSON *payload = cJSON_CreateObject();
        cJSON_AddNumberToObject(payload, "raw",     raw);
        cJSON_AddNumberToObject(payload, "pct",     pct);
        cJSON_AddNumberToObject(payload, "irrigar", irrigar);
        cJSON_AddNumberToObject(payload, "seco",    seco);
        cJSON_AddNumberToObject(payload, "molhado", molhado);
        cJSON_AddNumberToObject(payload, "limiar",  limiar);
        char *json_str = cJSON_PrintUnformatted(payload);
        cJSON_Delete(payload);

        if (json_str) {
            esp_mqtt_client_publish(mqtt_client, "ic/esp32/data", json_str, 0, 1, 0);
            ESP_LOGI("MQTT", "Publicado: %s", json_str);
            cJSON_free(json_str);
        }

        // 6. Atuar com base no resultado do WASM
        if (irrigar) {
            ESP_LOGW(LOG_TAG, "Solo seco — ativando irrigação.");
            gpio_set_level(LED_RED,   1);
            gpio_set_level(LED_GREEN, 0);
            gpio_set_level(RELAY_GPIO, 1);
            esp_mqtt_client_publish(mqtt_client, "ic/esp32/status", "irrigando", 0, 1, 0);
            vTaskDelay(pdMS_TO_TICKS(3000));
            gpio_set_level(RELAY_GPIO, 0);
            esp_mqtt_client_publish(mqtt_client, "ic/esp32/status", "rega finalizada", 0, 1, 0);
        } else {
            ESP_LOGI(LOG_TAG, "Solo OK.");
            gpio_set_level(LED_RED,   0);
            gpio_set_level(LED_GREEN, 1);
            gpio_set_level(RELAY_GPIO, 0);
            esp_mqtt_client_publish(mqtt_client, "ic/esp32/status", "solo ok", 0, 1, 0);
        }

        vTaskDelay(pdMS_TO_TICKS(3000));
    }

    return NULL;
}

// ============================================================
// APP MAIN
// ============================================================
void app_main(void) {
    init_hardware();
    wifi_init();
    vTaskDelay(pdMS_TO_TICKS(3000));
    mqtt_start();
    vTaskDelay(pdMS_TO_TICKS(2000));

    pthread_t t;
    pthread_attr_t tattr;
    pthread_attr_init(&tattr);
    pthread_attr_setstacksize(&tattr, 8192);
    pthread_create(&t, &tattr, iwasm_main, NULL);
}
