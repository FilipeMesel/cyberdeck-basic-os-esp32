#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_touch_xpt2046.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include "ui.h"

static const char *TAG = "CYD_STAGE3";

// --- Definições de Hardware do Display (HSPI / SPI2_HOST) ---
#define LCD_HOST        SPI2_HOST
#define LCD_PIXEL_CLOCK (40 * 1000 * 1000)

#define PIN_NUM_MISO    12
#define PIN_NUM_MOSI    13
#define PIN_NUM_CLK     14
#define PIN_NUM_CS      15
#define PIN_NUM_DC      2
#define PIN_NUM_RST     -1
#define PIN_NUM_BCKL    21

// --- Definições de Hardware do Touch XPT2046 (VSPI / SPI3_HOST) ---
#define TOUCH_HOST        SPI3_HOST
#define TOUCH_PIXEL_CLOCK (2500 * 1000) // 2.5 MHz

#define PIN_TOUCH_MISO    39
#define PIN_TOUCH_MOSI    32
#define PIN_TOUCH_CLK     25
#define PIN_TOUCH_CS      33
#define PIN_TOUCH_IRQ     36

// Handles globais
static esp_lcd_panel_io_handle_t io_handle = NULL;
static esp_lcd_panel_handle_t panel_handle = NULL;
static esp_lcd_touch_handle_t touch_handle = NULL;
static lv_disp_t *lvgl_disp = NULL;
static lv_indev_t *lvgl_touch_indev = NULL;

// Variáveis da UI de teste
static lv_obj_t *lbl_status = NULL;
static int click_count = 0;

// Liga o Backlight
static void lcd_backlight_init(void)
{
    gpio_config_t bk_gpio_config = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = 1ULL << PIN_NUM_BCKL
    };
    ESP_ERROR_CHECK(gpio_config(&bk_gpio_config));
    gpio_set_level(PIN_NUM_BCKL, 1);
}

// Inicialização do Display (Validada na Etapa 2)
static esp_err_t lcd_init(void)
{
    ESP_LOGI(TAG, "Inicializando barramento SPI do Display (HSPI)...");
    spi_bus_config_t buscfg = {
        .sclk_io_num = PIN_NUM_CLK,
        .mosi_io_num = PIN_NUM_MOSI,
        .miso_io_num = PIN_NUM_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 320 * 40 * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = PIN_NUM_DC,
        .cs_gpio_num = PIN_NUM_CS,
        .pclk_hz = LCD_PIXEL_CLOCK,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &io_handle));

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = PIN_NUM_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(io_handle, &panel_config, &panel_handle));

    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io_handle, 0x01, NULL, 0));
    vTaskDelay(pdMS_TO_TICKS(120));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));

    // Limpa a memória GRAM física (320x240)
    uint16_t *clear_buf = heap_caps_calloc(320 * 24, sizeof(uint16_t), MALLOC_CAP_DMA);
    if (clear_buf)
    {
        for (int y = 0; y < 240; y += 24)
        {
            esp_lcd_panel_draw_bitmap(panel_handle, 0, y, 320, y + 24, clear_buf);
        }
        free(clear_buf);
    }

    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, false));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));



    return ESP_OK;
}

// Inicialização do Touch XPT2046 no barramento VSPI
static esp_err_t touch_init(void)
{
    ESP_LOGI(TAG, "Inicializando barramento SPI do Touch (VSPI)...");
    spi_bus_config_t touch_buscfg = {
        .sclk_io_num = PIN_TOUCH_CLK,
        .mosi_io_num = PIN_TOUCH_MOSI,
        .miso_io_num = PIN_TOUCH_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(TOUCH_HOST, &touch_buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t tp_io_handle = NULL;
    esp_lcd_panel_io_spi_config_t tp_io_config = ESP_LCD_TOUCH_IO_SPI_XPT2046_CONFIG(PIN_TOUCH_CS);
    tp_io_config.pclk_hz = TOUCH_PIXEL_CLOCK;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)TOUCH_HOST, &tp_io_config, &tp_io_handle));

    // Mapeamento de coordenadas para coincidir com a tela Paisagem 320x240
        // Mapeamento de coordenadas nativo (240x320 -> swap_xy converte para 320x240)
    esp_lcd_touch_config_t tp_cfg = {
        .x_max = 240,                  // <-- Limite nativo antes do swap_xy
        .y_max = 320,                  // <-- Limite nativo antes do swap_xy
        .rst_gpio_num = -1,
        .int_gpio_num = -1,            // <-- Polling contínuo (evita falha de IRQ na CYD)
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = false,           // Converte 240x320 para Paisagem 320x240
            .mirror_x = false,          // Alinha eixo horizontal
            .mirror_y = true,          // <-- Alinha eixo vertical (alterado para true)
        },
    };


    ESP_LOGI(TAG, "Instalando driver XPT2046...");
    return esp_lcd_touch_new_spi_xpt2046(tp_io_handle, &tp_cfg, &touch_handle);
}

// Integração de Display e Touch no esp_lvgl_port
static esp_err_t lvgl_init(void)
{
    ESP_LOGI(TAG, "Inicializando esp_lvgl_port...");
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = 240 * 32,
        .double_buffer = false,
        .hres = 240,
        .vres = 320,
        .monochrome = false,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
        .flags = {
            .buff_dma = true,
            .swap_bytes = true,
        }};

    lvgl_disp = lvgl_port_add_disp(&disp_cfg);
    if (lvgl_disp == NULL) {
        return ESP_FAIL;
    }

    // Registra o Touch no LVGL
    const lvgl_port_touch_cfg_t touch_cfg = {
        .disp = lvgl_disp,
        .handle = touch_handle,
    };
    lvgl_touch_indev = lvgl_port_add_touch(&touch_cfg);
    if (lvgl_touch_indev == NULL) {
        return ESP_FAIL;
    }

    return ESP_OK;
}

// Callback executado quando o botão é pressionado
static void btn_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_CLICKED) {
        click_count++;
        lv_label_set_text_fmt(lbl_status, "Toques registrados: %d", click_count);
        ESP_LOGI(TAG, "Botao clicado! Total: %d", click_count);
    }
}

// Callback na tela inteira para depurar onde o dedo tocou
static void screen_touch_debug_cb(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_active();
    if (indev) {
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        ESP_LOGI(TAG, "Coordenada do toque -> X: %d | Y: %d", (int)p.x, (int)p.y);
    }
}

// Interface de Teste do Touch
static void create_touch_test_ui(void)
{
    lvgl_port_lock(0);

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0A192F), LV_PART_MAIN);
    lv_obj_add_event_cb(scr, screen_touch_debug_cb, LV_EVENT_PRESSED, NULL);

    // Título
    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "Etapa 3: Teste de Touch XPT2046");
    lv_obj_set_style_text_color(title, lv_color_hex(0x64FFDA), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 20);

    // Botão interativo no centro
    lv_obj_t *btn = lv_button_create(scr);
    lv_obj_set_size(btn, 180, 60);
    lv_obj_center(btn);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1D4ED8), LV_PART_MAIN);
    lv_obj_add_event_cb(btn, btn_event_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_label = lv_label_create(btn);
    lv_label_set_text(btn_label, "TOQUE AQUI");
    lv_obj_center(btn_label);

    // Label de contagem abaixo do botão
    lbl_status = lv_label_create(scr);
    lv_label_set_text(lbl_status, "Toques registrados: 0");
    lv_obj_set_style_text_color(lbl_status, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_align(lbl_status, LV_ALIGN_BOTTOM_MID, 0, -30);

    lvgl_port_unlock();
}

// Task do FreeRTOS que atualiza a UI de forma segura (Thread-Safe)
static void system_clock_task(void *pvParameters)
{
    uint32_t elapsed_seconds = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        elapsed_seconds++;

        // OBRIGATÓRIO: Trava o mutex do LVGL antes de alterar qualquer widget fora da task gráfica
        if (lvgl_port_lock(0)) {
            ui_update_uptime(elapsed_seconds);
            lvgl_port_unlock();
        }
    }
}

void app_main(void)
{
    lcd_backlight_init();
    ESP_ERROR_CHECK(lcd_init());
    ESP_ERROR_CHECK(touch_init());
    ESP_ERROR_CHECK(lvgl_init());

    // Ativa o bit MV (0x20) + MX (0x40) + BGR (0x08) = 0x68 para modo VERTICAL (240x320)
    // Se ficar de cabeça para baixo, troque 0x68 por 0xA8
    // 0x28 = MV (0x20) + BGR (0x08), sem espelhamento horizontal (texto da esquerda para a direita)
    uint8_t madctl_portrait = 0x28; 
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io_handle, 0x36, &madctl_portrait, 1));


    // Inicializa a UI modular protegida pelo mutex
    lvgl_port_lock(0);
    ui_init();
    lvgl_port_unlock();

    xTaskCreate(system_clock_task, "sys_clock", 3072, NULL, 2, NULL);
}

