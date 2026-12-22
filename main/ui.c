#include "ui.h"
#include "lvgl.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/etharp.h"
#include "lwip/ip4_addr.h"
#include "esp_netif_net_stack.h"
#include "ping/ping_sock.h"
#include <time.h>
#include <sys/time.h>
#include "esp_sntp.h"
#include "esp_lvgl_port.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define LED_R_PIN GPIO_NUM_4
#define LED_G_PIN GPIO_NUM_16
#define LED_B_PIN GPIO_NUM_17

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
#define MAX_RETRY          5

static lv_obj_t *ta_output = NULL; // Histórico do terminal
static lv_obj_t *ta_input  = NULL; // Linha de comando atual
static lv_obj_t *kb        = NULL; // Teclado virtual

// Estados do terminal para interação com Wi-Fi
typedef enum {
    TERM_STATE_CMD = 0,       // Aguardando comando normal
    TERM_STATE_SELECT_NET,    // Listou redes; aguarda número (1-5) ou outro comando
    TERM_STATE_ENTER_PASS     // Rede escolhida; aguarda senha
} term_state_t;

static term_state_t term_state = TERM_STATE_CMD;
static bool clock_active = false; // <-- Controla o relógio ao vivo na tela
static wifi_ap_record_t top_aps[5];
static int top_ap_count = 0;
static char selected_ssid[33] = {0};

static EventGroupHandle_t s_wifi_event_group = NULL;
static int s_retry_num = 0;
static bool wifi_initialized = false;

static void rgb_led_init(void)
{
    gpio_config_t io_conf = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << LED_R_PIN) | (1ULL << LED_G_PIN) | (1ULL << LED_B_PIN),
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));

    // Inicia com os três canais apagados (nível alto na CYD)
    gpio_set_level(LED_R_PIN, 1);
    gpio_set_level(LED_G_PIN, 1);
    gpio_set_level(LED_B_PIN, 1);
}

// --- Impressão segura (Thread-Safe) no terminal ---
static void term_print_safe(const char *text)
{
    if (lvgl_port_lock(0)) {
        lv_textarea_add_text(ta_output, text);
        lv_textarea_add_text(ta_output, "\n");
        lvgl_port_unlock();
    }
}

// Função auxiliar para imprimir texto no terminal
static void term_print(const char *text)
{
    lv_textarea_add_text(ta_output, text);
    lv_textarea_add_text(ta_output, "\n");
}

// --- Handlers e Inicialização do Wi-Fi ---
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        if (s_retry_num < MAX_RETRY) {
            s_retry_num++;
            char msg[48];
            snprintf(msg, sizeof(msg), "[WIFI] Tentativa %d/%d...", s_retry_num, MAX_RETRY);
            term_print_safe(msg);
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_once(void)
{
    if (wifi_initialized) return;

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    wifi_initialized = true;
}

// Comparador para ordenar redes do maior RSSI (mais forte) para o menor
static int compare_rssi(const void *a, const void *b)
{
    const wifi_ap_record_t *ap1 = (const wifi_ap_record_t *)a;
    const wifi_ap_record_t *ap2 = (const wifi_ap_record_t *)b;
    return (ap2->rssi - ap1->rssi);
}

// Task em segundo plano para escanear redes sem travar a tela
static void wifi_scan_task(void *pvParameters)
{
    wifi_init_once();
    esp_wifi_disconnect();

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false
    };

    if (esp_wifi_scan_start(&scan_cfg, true) == ESP_OK) {
        uint16_t ap_num = 0;
        esp_wifi_scan_get_ap_num(&ap_num);

        if (ap_num > 0) {
            wifi_ap_record_t *ap_list = malloc(sizeof(wifi_ap_record_t) * ap_num);
            if (ap_list) {
                esp_wifi_scan_get_ap_records(&ap_num, ap_list);
                qsort(ap_list, ap_num, sizeof(wifi_ap_record_t), compare_rssi);

                top_ap_count = (ap_num > 5) ? 5 : ap_num;
                memcpy(top_aps, ap_list, sizeof(wifi_ap_record_t) * top_ap_count);

                term_print_safe("Top redes (RSSI):");
                for (int i = 0; i < top_ap_count; i++) {
                    char line[64];
                    snprintf(line, sizeof(line), "%d: %s (%d)", i + 1, (char *)top_aps[i].ssid, top_aps[i].rssi);
                    term_print_safe(line);
                }
                term_print_safe("Digite 1-5 ou comando:");
                term_state = TERM_STATE_SELECT_NET;
                free(ap_list);
            }
        } else {
            term_print_safe("Nenhuma rede encontrada.");
            term_state = TERM_STATE_CMD;
        }
    } else {
        term_print_safe("Falha ao escanear.");
        term_state = TERM_STATE_CMD;
    }

    vTaskDelete(NULL);
}

// Task em segundo plano para conectar com até 5 tentativas
static void wifi_connect_task(void *pvParameters)
{
    char *password = (char *)pvParameters;
    wifi_init_once();

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, selected_ssid, sizeof(wifi_config.sta.ssid));
    strncpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password));
    free(password);

    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    s_retry_num = 0;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    esp_wifi_connect();

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE,
        pdFALSE,
        portMAX_DELAY
    );

    if (bits & WIFI_CONNECTED_BIT) {
        term_print_safe("WIFI CONECTADO");
    } else {
        term_print_safe("ERRO WIFI");
    }

    vTaskDelete(NULL);
}

// Callback executado a cada resposta recebida
static void ping_on_success(esp_ping_handle_t hdl, void *args)
{
    uint32_t elapsed_time;
    ip_addr_t target_addr;
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed_time, sizeof(elapsed_time));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));

    char msg[64];
    snprintf(msg, sizeof(msg), "Reply %s: %lums", ipaddr_ntoa(&target_addr), (unsigned long)elapsed_time);
    term_print_safe(msg);
}

// Callback executado quando um pacote estoura o tempo limite
static void ping_on_timeout(esp_ping_handle_t hdl, void *args)
{
    term_print_safe("Request timeout.");
}

// Callback executado ao finalizar os 4 pacotes
static void ping_on_end(esp_ping_handle_t hdl, void *args)
{
    uint32_t transmitted, received;
    esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &transmitted, sizeof(transmitted));
    esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &received, sizeof(received));

    char msg[64];
    snprintf(msg, sizeof(msg), "Fim: %lu env, %lu rec.", (unsigned long)transmitted, (unsigned long)received);
    term_print_safe(msg);

    esp_ping_delete_session(hdl);
}

// Task em segundo plano para resolver DNS e disparar o ping
static void ping_task(void *pvParameters)
{
    char *target = (char *)pvParameters;

    struct addrinfo hint = {0};
    struct addrinfo *res = NULL;
    hint.ai_family = AF_INET; // IPv4

    if (getaddrinfo(target, NULL, &hint, &res) != 0 || res == NULL) {
        term_print_safe("Erro: Host nao encontrado.");
        free(target);
        vTaskDelete(NULL);
        return;
    }

    ip_addr_t target_addr = {0};
    struct in_addr addr4 = ((struct sockaddr_in *)(res->ai_addr))->sin_addr;
    inet_addr_to_ip4addr(ip_2_ip4(&target_addr), &addr4);
    freeaddrinfo(res);

    esp_ping_config_t ping_config = ESP_PING_DEFAULT_CONFIG();
    ping_config.target_addr = target_addr;
    ping_config.count = 4; // Envia 4 pacotes

    esp_ping_callbacks_t cbs = {
        .on_ping_success = ping_on_success,
        .on_ping_timeout = ping_on_timeout,
        .on_ping_end = ping_on_end,
        .cb_args = NULL
    };

    esp_ping_handle_t ping_hdl;
    if (esp_ping_new_session(&ping_config, &cbs, &ping_hdl) == ESP_OK) {
        esp_ping_start(ping_hdl);
    } else {
        term_print_safe("Erro ao iniciar ping.");
    }

    free(target);
    vTaskDelete(NULL);
}

static void netscan_task(void *pvParameters)
{
    esp_netif_t *esp_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;

    if (!esp_netif || esp_netif_get_ip_info(esp_netif, &ip_info) != ESP_OK || ip_info.ip.addr == 0) {
        term_print_safe("No wifi");
        vTaskDelete(NULL);
        return;
    }

    // Obtém a interface de rede nativa do LwIP associada ao Wi-Fi STA
    struct netif *lwip_netif = (struct netif *)esp_netif_get_netif_impl(esp_netif);
    if (!lwip_netif) {
        term_print_safe("Erro interface LwIP.");
        vTaskDelete(NULL);
        return;
    }

    uint32_t net_prefix = ip_info.ip.addr & ip_info.netmask.addr;
    uint8_t my_last_octet = ip4_addr4(&ip_info.ip);
    int found_count = 0;

    term_print_safe("[NETSCAN] Varrendo 1-254...");

    // Varre em blocos de 16 IPs por vez para não saturar a fila ARP do LwIP
    for (int base = 1; base < 255; base += 16) {
        for (int offset = 0; offset < 16 && (base + offset) < 255; offset++) {
            uint8_t host = base + offset;
            if (host == my_last_octet) continue; // Pula o próprio ESP32

            ip4_addr_t target_ip;
            target_ip.addr = net_prefix | PP_HTONL(host);
            etharp_request(lwip_netif, &target_ip);
        }

        // Aguarda 150ms para os dispositivos do lote responderem ao ARP
        vTaskDelay(pdMS_TO_TICKS(150));

        // Verifica quais IPs deste lote entraram na tabela ARP
        for (int offset = 0; offset < 16 && (base + offset) < 255; offset++) {
            uint8_t host = base + offset;
            if (host == my_last_octet) continue;

            ip4_addr_t target_ip;
            target_ip.addr = net_prefix | PP_HTONL(host);

            struct eth_addr *eth_ret = NULL;
            const ip4_addr_t *ip_ret = NULL;

            if (etharp_find_addr(lwip_netif, &target_ip, &eth_ret, &ip_ret) >= 0 && eth_ret != NULL) {
                found_count++;
                char line[64];
                snprintf(line, sizeof(line), ".%d -> %02X:%02X:%02X:%02X:%02X:%02X",
                         host,
                         eth_ret->addr[0], eth_ret->addr[1], eth_ret->addr[2],
                         eth_ret->addr[3], eth_ret->addr[4], eth_ret->addr[5]);
                term_print_safe(line);
            }
        }
    }

    char summary[48];
    snprintf(summary, sizeof(summary), "Fim: %d hosts ativos.", found_count);
    term_print_safe(summary);

    vTaskDelete(NULL);
}

static void ntp_task(void *pvParameters)
{
    term_print_safe("[NTP] Sincronizando...");

    // Reinicia o serviço SNTP caso já tenha sido usado antes
    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }

    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.br");
    esp_sntp_setservername(1, "pool.ntp.org");
    esp_sntp_init();

    // Configura o fuso horário para o Brasil (UTC-3, sem horário de verão)
    setenv("TZ", "BRT3", 1);
    tzset();

    time_t now = 0;
    struct tm timeinfo = {0};
    int retry = 0;
    const int max_retries = 20; // 20 * 500ms = 10 segundos de limite

    // Aguarda o ano ser atualizado (sair de 1970)
    while (timeinfo.tm_year < (2024 - 1900) && ++retry <= max_retries) {
        vTaskDelay(pdMS_TO_TICKS(500));
        time(&now);
        localtime_r(&now, &timeinfo);
    }

    if (timeinfo.tm_year >= (2024 - 1900))
    {
        char time_buf[64];
        strftime(time_buf, sizeof(time_buf), "Data/Hora:\n%d/%m/%Y %H:%M:%S", &timeinfo);
        if (lvgl_port_lock(0))
        {
            lv_textarea_set_text(ta_output, time_buf);
            clock_active = true;
            lvgl_port_unlock();
        }
    }
    else
    {
        term_print_safe("Erro: Timeout NTP.");
    }

    vTaskDelete(NULL);
}

// Interpretador básico de comandos (estrutura inicial)
static void process_command(const char *cmd)
{
    if (strcmp(cmd, "INFO") == 0)
    {
        term_print(" INFO - Lista comandos");
        term_print(" WIFI - Top 5 redes RSSI");
        term_print(" IP   - Mostra IP atual");
        term_print(" PING <HOST/IP>");
        term_print(" NETINFO - Mostra detalhes da rede");
        term_print(" NETSCAN - Escaneia dispositivos na Wi-Fi");
        term_print(" CLOCK - Sincroniza data/hora via NTP");
        term_print(" DWRITE <R|G|B> <0|1>");
        term_print(" REBOOT - Reinicia o sistema");
        term_print(" CLEAR - Limpa a tela");
    }
    else if (strcmp(cmd, "CLEAR") == 0) {
        lv_textarea_set_text(ta_output, "");
    }
    else if (strcmp(cmd, "REBOOT") == 0) {
        term_print("Reiniciando...");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    else if (strcmp(cmd, "CLOCK") == 0)
    {
        lv_textarea_set_text(ta_output, "");
        if (!wifi_initialized || s_wifi_event_group == NULL ||
            !(xEventGroupGetBits(s_wifi_event_group) & WIFI_CONNECTED_BIT))
        {
            term_print("No wifi");
            return;
        }
        xTaskCreate(ntp_task, "ntp_task", 4096, NULL, 3, NULL);
    }

    else if (strcmp(cmd, "NETINFO") == 0) {
        esp_netif_ip_info_t ip_info;
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
            char msg[128];
            snprintf(msg, sizeof(msg), "IP: %d.%d.%d.%d\nMask: %d.%d.%d.%d\nGW: %d.%d.%d.%d",
                     IP2STR(&ip_info.ip), IP2STR(&ip_info.netmask), IP2STR(&ip_info.gw));
            term_print(msg);
        } else {
            term_print("Sem detalhes de rede.");
        }
    }
        else if (strcmp(cmd, "NETSCAN") == 0) {
        if (!wifi_initialized || s_wifi_event_group == NULL ||
            !(xEventGroupGetBits(s_wifi_event_group) & WIFI_CONNECTED_BIT)) {
            term_print("No wifi");
            return;
        }
        xTaskCreate(netscan_task, "netscan_task", 4096, NULL, 3, NULL);
    }
    else if (strncmp(cmd, "PING", 4) == 0)
    {
        // Verifica se está conectado ao Wi-Fi antes de tentar pingar
        if (!wifi_initialized || s_wifi_event_group == NULL ||
            !(xEventGroupGetBits(s_wifi_event_group) & WIFI_CONNECTED_BIT))
        {
            term_print("No wifi");
            return;
        }

        char host[48] = {0};
        if (sscanf(cmd + 4, " %47s", host) == 1)
        {
            char msg[64];
            snprintf(msg, sizeof(msg), "Pingando %s...", host);
            term_print(msg);

            char *host_copy = strdup(host);
            if (host_copy)
            {
                xTaskCreate(ping_task, "ping_task", 4096, host_copy, 3, NULL);
            }
        }
        else
        {
            term_print("Uso: PING <IP ou DOMINIO>");
        }
    }
    else if (strcmp(cmd, "IP") == 0) {
        esp_netif_ip_info_t ip_info;
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
            char ip_str[16];
            snprintf(ip_str, sizeof(ip_str), "%d.%d.%d.%d",
                     IP2STR(&ip_info.ip));
            term_print(ip_str);
        } else {
            term_print("Sem IP atribuido.");
        }
    }

    else if (strcmp(cmd, "WIFI") == 0) {
        
        lv_textarea_set_text(ta_output, "");
        term_print("[WIFI] Escaneando...");
        xTaskCreate(wifi_scan_task, "wifi_scan", 4096, NULL, 3, NULL);
    } 
    else if (strncmp(cmd, "DWRITE", 6) == 0) {
        char led_color;
        int val;
        if (sscanf(cmd + 6, " %c %d", &led_color, &val) == 2 && (val == 0 || val == 1)) {
            gpio_num_t target_pin = GPIO_NUM_NC;
            if (led_color == 'R') target_pin = LED_R_PIN;
            else if (led_color == 'G') target_pin = LED_G_PIN;
            else if (led_color == 'B') target_pin = LED_B_PIN;

            if (target_pin != GPIO_NUM_NC) {
                gpio_set_level(target_pin, val ? 0 : 1);
                char resp[48];
                snprintf(resp, sizeof(resp), "[OK] LED %c -> %s", led_color, val ? "ON" : "OFF");
                term_print(resp);
            } else {
                term_print("Erro: LED invalido (use R, G ou B).");
            }
        } else {
            term_print("Uso: DWRITE <R|G|B> <0|1>");
        }
    }
    else if (strlen(cmd) > 0) {
        term_print("Erro: Comando desconhecido.");
    }
}

static void handle_terminal_input(const char *input)
{
    if (strlen(input) == 0) return;

    // Se o relógio ao vivo estava rodando, para a atualização e limpa o terminal
    if (clock_active) {
        clock_active = false;
        lv_textarea_set_text(ta_output, "");
    }

    // 1. Se o terminal está aguardando a senha da rede escolhida
    if (term_state == TERM_STATE_ENTER_PASS) {
        term_print("> ********");
        term_print("[WIFI] Conectando...");

        // Volta o teclado para maiúsculas e retorna ao modo normal de comandos
        lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_UPPER);
        lv_textarea_set_placeholder_text(ta_input, "Digite um comando...");
        term_state = TERM_STATE_CMD;

        char *pass_copy = strdup(input);
        if (pass_copy) {
            xTaskCreate(wifi_connect_task, "wifi_conn", 4096, pass_copy, 3, NULL);
        }
        return;
    }

    // Ecoa o que o usuário digitou
    char echo_buf[64];
    snprintf(echo_buf, sizeof(echo_buf), "> %s", input);
    term_print(echo_buf);

    // 2. Se o usuário acabou de listar redes e digitou 1..5
    if (term_state == TERM_STATE_SELECT_NET) {
        if (strlen(input) == 1 && input[0] >= '1' && input[0] <= ('0' + top_ap_count)) {
            int idx = input[0] - '1';
            strncpy(selected_ssid, (char *)top_aps[idx].ssid, sizeof(selected_ssid));

            char prompt[64];
            snprintf(prompt, sizeof(prompt), "Senha para %s:", selected_ssid);
            term_print(prompt);

            // Muda o teclado para minúsculas para facilitar senhas
            lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
            lv_textarea_set_placeholder_text(ta_input, "Digite a senha...");
            term_state = TERM_STATE_ENTER_PASS;
            return;
        } else {
            // Se digitou qualquer outro texto/comando, sai da seleção e executa o comando
            term_state = TERM_STATE_CMD;
        }
    }

    // 3. Execução normal de comandos
    process_command(input);
}

// Evento acionado ao pressionar ENTER (OK) no teclado
static void kb_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY)
    {
        const char *txt = lv_textarea_get_text(ta_input);
        handle_terminal_input(txt);
        lv_textarea_set_text(ta_input, "");
    }
}

void ui_init(void)
{
    rgb_led_init();
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x050505), LV_PART_MAIN);
    lv_obj_set_scrollable(scr, false);
    // 1. Área de Saída do Terminal
    ta_output = lv_textarea_create(scr);
    lv_obj_set_size(ta_output, 240, 143);
    lv_obj_align(ta_output, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(ta_output, lv_color_hex(0x050505), LV_PART_MAIN);
    lv_obj_set_style_text_color(ta_output, lv_color_hex(0x00FF41), LV_PART_MAIN);
    lv_obj_set_style_border_width(ta_output, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(ta_output, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(ta_output, 4, LV_PART_MAIN);
    lv_obj_set_style_text_font(ta_output, &lv_font_montserrat_14, LV_PART_MAIN);

    // Habilita o toque e a rolagem vertical com o dedo
    lv_obj_set_clickable(ta_output, true);
    lv_obj_set_scrollable(ta_output, true);
    lv_obj_set_scroll_dir(ta_output, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(ta_output, LV_SCROLLBAR_MODE_AUTO);
    // Esconde o cursor piscante de edição dentro do histórico
    lv_obj_set_style_opa(ta_output, LV_OPA_TRANSP, LV_PART_CURSOR);

    // 2. Linha de Entrada
    ta_input = lv_textarea_create(scr);
    lv_obj_set_size(ta_input, 240, 32);
    lv_obj_align(ta_input, LV_ALIGN_TOP_MID, 0, 143);
    lv_textarea_set_one_line(ta_input, true);
    lv_textarea_set_placeholder_text(ta_input, "Digite um comando...");
    lv_obj_set_style_bg_color(ta_input, lv_color_hex(0x0F1F0F), LV_PART_MAIN);
    lv_obj_set_style_text_color(ta_input, lv_color_hex(0x00FF41), LV_PART_MAIN);
    lv_obj_set_style_border_color(ta_input, lv_color_hex(0x008F11), LV_PART_MAIN);
    lv_obj_set_style_border_width(ta_input, 1, LV_PART_MAIN);
    lv_obj_set_style_border_side(ta_input, LV_BORDER_SIDE_TOP | LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
    lv_obj_set_style_radius(ta_input, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(ta_input, 5, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(ta_input, 4, LV_PART_MAIN);
    lv_obj_set_style_text_font(ta_input, &lv_font_montserrat_14, LV_PART_MAIN);
    // 3. Teclado Virtual
    kb = lv_keyboard_create(scr);
    lv_obj_set_size(kb, 240, 145);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_UPPER);
    lv_keyboard_set_textarea(kb, ta_input);
    lv_obj_add_event_cb(kb, kb_event_cb, LV_EVENT_READY, NULL);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x0A0A0A), LV_PART_MAIN);
    lv_obj_set_style_pad_all(kb, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_gap(kb, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x142614), LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, lv_color_hex(0x00FF41), LV_PART_ITEMS);
    lv_obj_set_style_border_color(kb, lv_color_hex(0x008F11), LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 1, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 2, LV_PART_ITEMS);
    term_print("CYBERDECK BASIC OS v0.1");
    term_print("Digite INFO para ajuda.\n");
}

void ui_update_uptime(uint32_t seconds)
{
    (void)seconds;

    if (clock_active && ta_output != NULL) {
        time_t now;
        struct tm timeinfo;
        time(&now);
        localtime_r(&now, &timeinfo);

        char time_buf[64];
        strftime(time_buf, sizeof(time_buf), "Data/Hora:\n%d/%m/%Y %H:%M:%S", &timeinfo);
        lv_textarea_set_text(ta_output, time_buf);
    }
}

