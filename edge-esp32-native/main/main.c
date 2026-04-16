// main.c — Host ESP-IDF (nativo, sem WAMR)
// Mesma lógica de controle do projeto WAMR, mas process() roda
// diretamente em C nativo no Xtensa — sem runtime WebAssembly.

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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
#define LOG_TAG "NATIVO_IRRIGADOR"

// ============================================================
// CALIBRAÇÃO (atualizável via MQTT)
// ============================================================
volatile int g_adc_seco    = 2600;
volatile int g_adc_molhado = 1100;
volatile int g_limiar_seco = 1700;

// ============================================================
// process() — mesma lógica do guest.c, rodando nativamente
// Retorno empacotado: bits [7:0] = umidade %, bit [8] = flag irrigar
// ============================================================
static int process(int raw_adc, int adc_seco, int adc_molhado, int limiar) {
    int range = adc_seco - adc_molhado;
    if (range <= 0) range = 1;

    int pct = 100 - ((raw_adc - adc_molhado) * 100 / range);
    if (pct > 100) pct = 100;
    if (pct < 0)   pct = 0;

    int irrigar = (raw_adc > limiar) ? 1 : 0;

    return (irrigar << 8) | (pct & 0xFF);
}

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
// CONTROL TASK — loop de controle com process() nativo
// ============================================================
void control_task(void *arg) {

    ESP_LOGI(LOG_TAG, "Modo NATIVO. Iniciando loop de controle.");

    while (1) {
        // 1. Ler sensor
        int raw = read_sensor_raw();

        // 2. Snapshot thread-safe dos parâmetros de calibração
        int seco    = g_adc_seco;
        int molhado = g_adc_molhado;
        int limiar  = g_limiar_seco;

        // 3. Chamar process() nativo diretamente
        int result  = process(raw, seco, molhado, limiar);

        // 4. Desempacotar resultado (mesmo formato do guest WASM)
        int pct     = result & 0xFF;
        int irrigar = (result >> 8) & 0x1;

        ESP_LOGI(LOG_TAG, "Nativo → pct=%d%% irrigar=%d", pct, irrigar);

        // 5. Publicar telemetria MQTT (mesmo tópico/formato do projeto WASM)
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

        // 6. Atuar
        if (irrigar) {
            ESP_LOGW(LOG_TAG, "Solo seco — ativando irrigação.");
            gpio_set_level(LED_RED,    1);
            gpio_set_level(LED_GREEN,  0);
            gpio_set_level(RELAY_GPIO, 1);
            esp_mqtt_client_publish(mqtt_client, "ic/esp32/status", "irrigando", 0, 1, 0);
            vTaskDelay(pdMS_TO_TICKS(3000));
            gpio_set_level(RELAY_GPIO, 0);
            esp_mqtt_client_publish(mqtt_client, "ic/esp32/status", "rega finalizada", 0, 1, 0);
        } else {
            ESP_LOGI(LOG_TAG, "Solo OK.");
            gpio_set_level(LED_RED,    0);
            gpio_set_level(LED_GREEN,  1);
            gpio_set_level(RELAY_GPIO, 0);
            esp_mqtt_client_publish(mqtt_client, "ic/esp32/status", "solo ok", 0, 1, 0);
        }

        vTaskDelay(pdMS_TO_TICKS(3000));
    }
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

    xTaskCreate(control_task, "control_task", 4096, NULL, 5, NULL);
}
