/*
 * esp_ppp - ESP32 WiFi-to-PPP gateway
 *
 * Connects to a WiFi access point as a station, then runs a PPP server
 * over UART. A peer MCU that dials in as a PPP client (server IP
 * 192.168.11.1, client IP 192.168.11.2, no auth) gets NAT'd internet
 * access through the ESP32's WiFi connection.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "eppp_link.h"

static const char *TAG = "esp_ppp";

/* Default WiFi credentials of the access point the ESP32 connects to for
 * internet access. If the connection fails, the user is prompted for new
 * credentials over the serial console instead. */
#define WIFI_SSID_DEFAULT     "changeme"
#define WIFI_PASSWORD_DEFAULT "changeme"

/* Sizes match wifi_sta_config_t's ssid[32]/password[64] fields, plus a NUL. */
#define WIFI_SSID_LEN     33
#define WIFI_PASSWORD_LEN 65

#define WIFI_NVS_NAMESPACE    "wifi_cfg"
#define WIFI_NVS_KEY_SSID     "ssid"
#define WIFI_NVS_KEY_PASSWORD "password"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

#define LED_GPIO         GPIO_NUM_10   /* active low */
#define LED_BLINK_PERIOD_US (500 * 1000)
#define LED_BLINK_FAST_PERIOD_US (100 * 1000)

static EventGroupHandle_t s_wifi_event_group;
static int s_retry_num = 0;
static esp_timer_handle_t s_led_timer;
static bool s_wifi_started = false;

/* Starts the LED blinking at the given period, restarting the timer if it's
 * already running at a different period. */
static void led_blink_start(uint64_t period_us)
{
    if (esp_timer_is_active(s_led_timer)) {
        ESP_ERROR_CHECK(esp_timer_stop(s_led_timer));
    }
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_led_timer, period_us));
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry_num < CONFIG_ESP_PPP_WIFI_MAXIMUM_RETRY) {
            s_retry_num++;
            ESP_LOGI(TAG, "retrying WiFi connection (%d/%d)", s_retry_num, CONFIG_ESP_PPP_WIFI_MAXIMUM_RETRY);
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *) event_data;
        ESP_LOGI(TAG, "connected, got IP:" IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        led_blink_start(LED_BLINK_PERIOD_US);
    }
}

static void wifi_sta_setup(void)
{
    s_wifi_event_group = xEventGroupCreate();

    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                          &wifi_event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                          &wifi_event_handler, NULL, &instance_got_ip));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
}

/* Attempts to connect to the given AP, retrying up to
 * CONFIG_ESP_PPP_WIFI_MAXIMUM_RETRY times. Returns true once connected. */
static bool wifi_connect(const char *ssid, const char *password)
{
    s_retry_num = 0;
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    wifi_config_t wifi_config = { 0 };
    snprintf((char *)wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid), "%s", ssid);
    snprintf((char *)wifi_config.sta.password, sizeof(wifi_config.sta.password), "%s", password);
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    ESP_LOGI(TAG, "connecting to SSID:%s", ssid);

    if (!s_wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start()); /* triggers WIFI_EVENT_STA_START -> esp_wifi_connect() */
        s_wifi_started = true;
    } else {
        esp_wifi_connect();
    }

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                            pdFALSE, pdFALSE, portMAX_DELAY);
    if (bits & WIFI_FAIL_BIT) {
        ESP_LOGE(TAG, "failed to connect to SSID:%s", ssid);
        led_blink_start(LED_BLINK_FAST_PERIOD_US);
        return false;
    }

    return true;
}

/* Reads a single line from the serial console into buf, echoing input back
 * (as '*' if mask is set) since the console doesn't echo on its own. */
static void read_line(char *buf, size_t buf_len, bool mask)
{
    size_t len = 0;
    for (;;) {
        int c = getchar();
        if (c == '\r' || c == '\n') {
            break;
        } else if (c == 0x7f || c == 0x08) { /* backspace/delete */
            if (len > 0) {
                len--;
                fputs("\b \b", stdout);
                fflush(stdout);
            }
        } else if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(10));
        } else if (len < buf_len - 1) {
            buf[len++] = (char) c;
            putchar(mask ? '*' : c);
            fflush(stdout);
        }
    }
    buf[len] = '\0';
    printf("\r\n");
}

/* Loads previously saved WiFi credentials from NVS into ssid/password. If
 * none are stored yet (first boot), the compiled-in defaults are left as-is. */
static bool load_wifi_credentials(char *ssid, size_t ssid_len, char *password, size_t password_len)
{
    nvs_handle_t handle;
    if (nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }

    size_t len = ssid_len;
    esp_err_t err = nvs_get_str(handle, WIFI_NVS_KEY_SSID, ssid, &len);
    if(err == ESP_OK) {    
      len = password_len;
      err = nvs_get_str(handle, WIFI_NVS_KEY_PASSWORD, password, &len);
    }
      
    nvs_close(handle);

    return err == ESP_OK;
}

/* Persists ssid/password to NVS (flash) so they survive reboots. */
static void save_wifi_credentials(const char *ssid, const char *password)
{
    nvs_handle_t handle;
    ESP_ERROR_CHECK(nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &handle));
    ESP_ERROR_CHECK(nvs_set_str(handle, WIFI_NVS_KEY_SSID, ssid));
    ESP_ERROR_CHECK(nvs_set_str(handle, WIFI_NVS_KEY_PASSWORD, password));
    ESP_ERROR_CHECK(nvs_commit(handle));
    nvs_close(handle);
}

/* Prompts the user over the serial console for a new SSID/password, e.g.
 * after a connection failure, and writes them into ssid/password. */
static void prompt_wifi_credentials(char *ssid, size_t ssid_len, char *password, size_t password_len)
{
    printf("\r\n--- WiFi setup ---\r\n");

    printf("SSID: ");
    fflush(stdout);
    read_line(ssid, ssid_len, false);

    printf("Password: ");
    fflush(stdout);
    read_line(password, password_len, true);
}

static void ppp_ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_id == IP_EVENT_PPP_GOT_IP) {
        if (esp_timer_is_active(s_led_timer)) {
            ESP_ERROR_CHECK(esp_timer_stop(s_led_timer));
        }
        gpio_set_level(LED_GPIO, 0); /* on */
    } else if (event_id == IP_EVENT_PPP_LOST_IP) {
        ESP_LOGI(TAG, "PPP link lost");
        led_blink_start(LED_BLINK_PERIOD_US);
    }
}

static void led_blink_timer_cb(void *arg)
{
    static bool led_on = false;
    led_on = !led_on;
    gpio_set_level(LED_GPIO, led_on ? 0 : 1); /* active low */
}

static void led_blink_init(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    gpio_set_level(LED_GPIO, 1); /* off */

    const esp_timer_create_args_t timer_args = {
        .callback = &led_blink_timer_cb,
        .name = "led_blink",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_led_timer));
}

void app_main(void)
{
    led_blink_init();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_GOT_IP, &ppp_ip_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_LOST_IP, &ppp_ip_event_handler, NULL));

    wifi_sta_setup();

    bool wifi_credentials_have_changed = false;
    char wifi_ssid[WIFI_SSID_LEN] = WIFI_SSID_DEFAULT;
    char wifi_password[WIFI_PASSWORD_LEN] = WIFI_PASSWORD_DEFAULT;
    if(!load_wifi_credentials(wifi_ssid, sizeof(wifi_ssid), wifi_password, sizeof(wifi_password))) {
      printf("\r\nNo WiFi config present.\r\n");
      led_blink_start(LED_BLINK_FAST_PERIOD_US);
      prompt_wifi_credentials(wifi_ssid, sizeof(wifi_ssid), wifi_password, sizeof(wifi_password));
      wifi_credentials_have_changed = true;
    }

    while (!wifi_connect(wifi_ssid, wifi_password)) {
      printf("\r\nFailed to connect to \"%s\".\r\n", wifi_ssid);
      prompt_wifi_credentials(wifi_ssid, sizeof(wifi_ssid), wifi_password, sizeof(wifi_password));
      wifi_credentials_have_changed = true;
    }

    // successful connection with new credentials? Save them!
    if(wifi_credentials_have_changed)
      save_wifi_credentials(wifi_ssid, wifi_password);
      
    eppp_config_t config = EPPP_DEFAULT_SERVER_CONFIG();
    config.transport = EPPP_TRANSPORT_UART;
    config.uart.port = CONFIG_ESP_PPP_UART_PORT_NUM;
    config.uart.tx_io = CONFIG_ESP_PPP_UART_TX_PIN;
    config.uart.rx_io = CONFIG_ESP_PPP_UART_RX_PIN;
    config.uart.baud = CONFIG_ESP_PPP_UART_BAUDRATE;

    ESP_LOGI(TAG, "waiting for PPP client on UART%d (tx=%d rx=%d baud=%d)",
             config.uart.port, config.uart.tx_io, config.uart.rx_io, config.uart.baud);

    esp_netif_t *ppp_netif = eppp_listen(&config);
    if (ppp_netif == NULL) {
        ESP_LOGE(TAG, "failed to set up PPP server");
        return;
    }

    ESP_ERROR_CHECK(esp_netif_napt_enable(ppp_netif));
    ESP_LOGI(TAG, "PPP client connected, NAT to WiFi enabled (server=192.168.11.1 client=192.168.11.2)");
}
