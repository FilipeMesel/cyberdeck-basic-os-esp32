#pragma once

#include <stdint.h>
#include <stdbool.h>

/**
 * @brief Inicializa todas as telas, a barra de status fixa (lv_layer_top)
 *        e carrega a tela principal.
 */
void ui_init(void);

/**
 * @brief Atualiza o relógio/uptime na barra de status superior.
 *        Deve ser chamada com lvgl_port_lock() ativo.
 */
void ui_update_uptime(uint32_t seconds);
