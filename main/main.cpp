#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "bsp_twatch_ultra.hpp"

namespace {

constexpr const char *kTag            = "AptFlasher";
constexpr const char *kFactoryBinPath = "/sdcard/factory.bin";
constexpr size_t      kEraseBlockSize = 64 * 1024;
constexpr size_t      kWriteChunkSize = 4096;

lv_obj_t *s_lbl_info    = nullptr;
lv_obj_t *s_lbl_status  = nullptr;
lv_obj_t *s_bar         = nullptr;
lv_obj_t *s_btn_primary = nullptr;
lv_obj_t *s_btn_cancel  = nullptr;

volatile bool s_action_flash  = false;
volatile bool s_action_cancel = false;
volatile bool s_flashing      = false;

struct BinInfo {
    bool        exists = false;
    bool        valid = false;
    uint32_t    size = 0;
    std::string project;
    std::string version;
    std::string error;
};

void ui_set_status(const char *text, uint32_t hex_color = 0xE2E8F0)
{
    if (bsp_display_lock(100)) {
        if (s_lbl_status) {
            lv_obj_set_style_text_color(s_lbl_status, lv_color_hex(hex_color), 0);
            lv_label_set_text(s_lbl_status, text ? text : "");
        }
        bsp_display_unlock();
    }
}

void ui_set_progress(int pct)
{
    if (bsp_display_lock(80)) {
        if (s_bar) lv_bar_set_value(s_bar, pct, LV_ANIM_OFF);
        bsp_display_unlock();
    }
}

void ui_hide_buttons(void)
{
    if (bsp_display_lock(100)) {
        if (s_btn_primary) lv_obj_add_flag(s_btn_primary, LV_OBJ_FLAG_HIDDEN);
        if (s_btn_cancel)  lv_obj_add_flag(s_btn_cancel, LV_OBJ_FLAG_HIDDEN);
        bsp_display_unlock();
    }
}

void ui_show_return_only(void)
{
    if (bsp_display_lock(100)) {
        if (s_btn_primary) lv_obj_add_flag(s_btn_primary, LV_OBJ_FLAG_HIDDEN);
        if (s_btn_cancel)  lv_obj_clear_flag(s_btn_cancel, LV_OBJ_FLAG_HIDDEN);
        bsp_display_unlock();
    }
}

void reboot_to_factory(void)
{
    const esp_partition_t *fpart = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    if (fpart) {
        esp_err_t err = esp_ota_set_boot_partition(fpart);
        ESP_LOGI(kTag, "Boot partition -> factory (%s)", esp_err_to_name(err));
    }
    ui_set_status("Reiniciando no Factory OS...", 0x38BDF8);
    vTaskDelay(pdMS_TO_TICKS(350));
    esp_restart();
}

BinInfo inspect_factory_bin(const esp_partition_t *fpart)
{
    BinInfo info;
    if (!bsp_sd_is_mounted()) {
        info.error = "SD Card nao montado";
        return info;
    }

    struct stat st = {};
    if (stat(kFactoryBinPath, &st) != 0) {
        return info; // exists == false
    }
    info.exists = true;

    if (st.st_size < 512) {
        info.error = "factory.bin muito pequeno/corrompido";
        return info;
    }
    info.size = static_cast<uint32_t>(st.st_size);

    if (!fpart || info.size > fpart->size) {
        info.error = "factory.bin maior que a particao factory";
        return info;
    }

    FILE *f = fopen(kFactoryBinPath, "rb");
    if (!f) {
        info.error = "Falha ao abrir /sdcard/factory.bin";
        return info;
    }

    uint8_t head[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)] = {};
    size_t rd = fread(head, 1, sizeof(head), f);
    fclose(f);
    if (rd < sizeof(head)) {
        info.error = "Cabecalho incompleto no factory.bin";
        return info;
    }

    esp_image_header_t hdr = {};
    memcpy(&hdr, head, sizeof(hdr));
    if (hdr.magic != ESP_IMAGE_HEADER_MAGIC || hdr.chip_id != ESP_CHIP_ID_ESP32S3) {
        info.error = "Binario invalido ou nao e ESP32-S3";
        return info;
    }

    esp_app_desc_t desc = {};
    memcpy(&desc, head + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(desc));
    if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        info.error = "Sem esp_app_desc (use o .bin puro do app)";
        return info;
    }

    char proj[33] = {};
    char ver[33]  = {};
    memcpy(proj, desc.project_name, 32);
    memcpy(ver, desc.version, 32);
    info.project = proj;
    info.version = ver;
    info.valid   = true;
    return info;
}

bool flash_factory_partition(const esp_partition_t *fpart, uint32_t bin_size, std::string &out_err)
{
    FILE *f = fopen(kFactoryBinPath, "rb");
    if (!f) {
        out_err = "Falha ao abrir /sdcard/factory.bin";
        return false;
    }

    auto *buf = static_cast<uint8_t *>(
        heap_caps_malloc(kWriteChunkSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!buf) {
        fclose(f);
        out_err = "Sem SRAM para buffer de gravacao";
        return false;
    }

    // 1. Apaga apenas o necessario (alinhado a 64 KB) em passos para nao travar WDT/UI
    size_t erase_total = (static_cast<size_t>(bin_size) + (kEraseBlockSize - 1U)) & ~(kEraseBlockSize - 1U);
    if (erase_total > fpart->size) erase_total = fpart->size;

    for (size_t off = 0; off < erase_total; off += kEraseBlockSize) {
        size_t len = std::min(kEraseBlockSize, erase_total - off);
        esp_err_t err = esp_partition_erase_range(fpart, off, len);
        if (err != ESP_OK) {
            heap_caps_free(buf);
            fclose(f);
            out_err = std::string("Erro ao apagar Flash: ") + esp_err_to_name(err);
            return false;
        }
        int pct = static_cast<int>(((off + len) * 25ULL) / erase_total); // 0..25%
        char msg[80];
        snprintf(msg, sizeof(msg), "Apagando factory... (%d%%)", pct);
        ui_set_status(msg, 0xFBBF24);
        ui_set_progress(pct);
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    // 2. Grava o binario em blocos de 4 KB
    uint32_t written = 0;
    int last_pct = -1;
    while (written < bin_size) {
        size_t chunk = std::min<size_t>(kWriteChunkSize, static_cast<size_t>(bin_size - written));
        size_t rd = fread(buf, 1, chunk, f);
        if (rd == 0) {
            heap_caps_free(buf);
            fclose(f);
            out_err = "Erro de leitura do SD durante gravacao";
            return false;
        }

        esp_err_t err = esp_partition_write(fpart, written, buf, rd);
        if (err != ESP_OK) {
            heap_caps_free(buf);
            fclose(f);
            out_err = std::string("Erro ao gravar Flash: ") + esp_err_to_name(err);
            return false;
        }
        written += static_cast<uint32_t>(rd);

        int pct = 25 + static_cast<int>((static_cast<uint64_t>(written) * 70ULL) / bin_size); // 25..95%
        if (pct != last_pct) {
            last_pct = pct;
            char msg[80];
            snprintf(msg, sizeof(msg), "Gravando factory... (%d%%)", pct);
            ui_set_status(msg, 0x38BDF8);
            ui_set_progress(pct);
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }

    heap_caps_free(buf);
    fclose(f);

    // 3. Verifica integridade completa da imagem gravada (checksum + SHA-256)
    ui_set_status("Verificando integridade da Flash...", 0xA78BFA);
    ui_set_progress(97);

    esp_partition_pos_t pos = {};
    pos.offset = fpart->address;
    pos.size   = fpart->size;
    esp_image_metadata_t meta = {};
    esp_err_t verr = esp_image_verify(ESP_IMAGE_VERIFY, &pos, &meta);
    if (verr != ESP_OK) {
        out_err = std::string("Verificacao falhou: ") + esp_err_to_name(verr);
        return false;
    }

    ui_set_progress(100);
    return true;
}

void build_ui(const esp_partition_t *running, const esp_partition_t *fpart,
              const BinInfo &bin, uint8_t bat_pct)
{
    if (!bsp_display_lock(0)) return;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, LV_SYMBOL_DOWNLOAD " Factory Flasher");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    // Card de informacoes
    lv_obj_t *card = lv_obj_create(scr);
    lv_obj_set_size(card, 374, 175);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 68);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x111827), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x1F2937), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_pad_all(card, 14, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    esp_app_desc_t fdesc = {};
    std::string cur_fver = "desconhecida";
    if (fpart && esp_ota_get_partition_description(fpart, &fdesc) == ESP_OK && fdesc.version[0]) {
        cur_fver = fdesc.version;
    }

    char ibuf[320];
    if (bin.valid) {
        snprintf(ibuf, sizeof(ibuf),
                 "Slot atual: %s  |  Bateria: %u%%\n"
                 "Factory atual: v%s\n"
                 "Novo arquivo: /sdcard/factory.bin\n"
                 "Projeto: %s  (v%s)\n"
                 "Tamanho: %.2f MB / %.2f MB",
                 running ? running->label : "?",
                 (unsigned)bat_pct,
                 cur_fver.c_str(),
                 bin.project.c_str(), bin.version.c_str(),
                 static_cast<double>(bin.size) / (1024.0 * 1024.0),
                 fpart ? (static_cast<double>(fpart->size) / (1024.0 * 1024.0)) : 0.0);
    } else {
        snprintf(ibuf, sizeof(ibuf),
                 "Slot atual: %s  |  Bateria: %u%%\n"
                 "Factory atual: v%s\n"
                 "SD Card: %s\n"
                 "Status: %s",
                 running ? running->label : "?",
                 (unsigned)bat_pct,
                 cur_fver.c_str(),
                 bsp_sd_is_mounted() ? "Montado" : "Ausente",
                 bin.exists ? bin.error.c_str() : "Nenhum /sdcard/factory.bin (Modo Teste)");
    }

    s_lbl_info = lv_label_create(card);
    lv_label_set_text(s_lbl_info, ibuf);
    lv_obj_set_style_text_font(s_lbl_info, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_info, lv_color_hex(0xE2E8F0), 0);
    lv_label_set_long_mode(s_lbl_info, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_lbl_info, 344);

    // Barra de progresso
    s_bar = lv_bar_create(scr);
    lv_obj_set_size(s_bar, 360, 18);
    lv_obj_align(s_bar, LV_ALIGN_TOP_MID, 0, 266);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(0x10B981), LV_PART_INDICATOR);

    s_lbl_status = lv_label_create(scr);
    lv_label_set_text(s_lbl_status, "Pronto");
    lv_obj_set_style_text_font(s_lbl_status, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_status, lv_color_white(), 0);
    lv_label_set_long_mode(s_lbl_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_lbl_status, 360);
    lv_obj_set_style_text_align(s_lbl_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lbl_status, LV_ALIGN_TOP_MID, 0, 298);

    // Botao primario (Gravar Agora)
    s_btn_primary = lv_button_create(scr);
    lv_obj_set_size(s_btn_primary, 340, 48);
    lv_obj_align(s_btn_primary, LV_ALIGN_BOTTOM_MID, 0, -90);
    lv_obj_set_style_radius(s_btn_primary, 12, 0);
    lv_obj_set_style_bg_color(s_btn_primary, lv_color_hex(0x10B981), 0);
    lv_obj_add_event_cb(s_btn_primary, [](lv_event_t *) {
        if (!s_flashing) s_action_flash = true;
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *pl = lv_label_create(s_btn_primary);
    lv_label_set_text(pl, LV_SYMBOL_OK " Gravar Factory Agora");
    lv_obj_set_style_text_font(pl, &lv_font_montserrat_16, 0);
    lv_obj_center(pl);
    if (!bin.valid) lv_obj_add_flag(s_btn_primary, LV_OBJ_FLAG_HIDDEN);

    // Botao secundario (Cancelar / Voltar ao Factory)
    s_btn_cancel = lv_button_create(scr);
    lv_obj_set_size(s_btn_cancel, 340, 48);
    lv_obj_align(s_btn_cancel, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_set_style_radius(s_btn_cancel, 12, 0);
    lv_obj_set_style_bg_color(s_btn_cancel, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(s_btn_cancel, [](lv_event_t *) {
        if (!s_flashing) s_action_cancel = true;
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *cl = lv_label_create(s_btn_cancel);
    lv_label_set_text(cl, LV_SYMBOL_LEFT " Voltar ao Factory OS");
    lv_obj_set_style_text_font(cl, &lv_font_montserrat_16, 0);
    lv_obj_center(cl);

    bsp_display_unlock();
}

} // namespace

extern "C" void app_main(void)
{
    ESP_LOGI(kTag, "Iniciando apt_flasher...");
    if (!bsp_init()) {
        ESP_LOGE(kTag, "Falha no BSP!");
        vTaskDelay(pdMS_TO_TICKS(1500));
        reboot_to_factory();
    }
    bsp_display_set_brightness(80);

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *fpart = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);

    BspBatteryInfo bat = {};
    bsp_get_battery_info(bat);

    BinInfo bin = inspect_factory_bin(fpart);
    build_ui(running, fpart, bin, bat.percent);

    // Caso 1: sem factory.bin valido -> modo teste/diagnostico de multiboot
    if (!bin.valid) {
        ui_set_status(bin.exists ? bin.error.c_str()
                                 : "Multiboot OK! Toque abaixo para voltar.",
                      bin.exists ? 0xF87171 : 0x34D399);
        while (!s_action_cancel) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        reboot_to_factory();
    }

    // Caso 2: factory.bin valido -> contagem regressiva (pausada se bateria < 15%)
    bool low_bat = (bat.percent > 0 && bat.percent < 15);
    if (low_bat) {
        ui_set_status("Bateria baixa (<15%)! Conecte USB ou toque em Gravar.", 0xFBBF24);
        while (!s_action_flash && !s_action_cancel) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    } else {
        for (int sec = 5; sec > 0 && !s_action_flash && !s_action_cancel; sec--) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Gravacao automatica em %ds... (toque para cancelar)", sec);
            ui_set_status(msg, 0xFBBF24);
            for (int t = 0; t < 20 && !s_action_flash && !s_action_cancel; t++) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
        }
        if (!s_action_cancel) s_action_flash = true;
    }

    if (s_action_cancel) {
        reboot_to_factory();
    }

    // Executa a gravacao na particao factory
    s_flashing = true;
    ui_hide_buttons();

    std::string err;
    bool ok = flash_factory_partition(fpart, bin.size, err);
    s_flashing = false;

    if (ok) {
        remove(kFactoryBinPath);
        ui_set_status("Factory atualizado e verificado! Reiniciando...", 0x34D399);
        vTaskDelay(pdMS_TO_TICKS(1200));
        reboot_to_factory();
    } else {
        ESP_LOGE(kTag, "Falha na gravacao: %s", err.c_str());
        ui_set_status(err.c_str(), 0xF87171);
        ui_show_return_only();
        while (!s_action_cancel) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        reboot_to_factory();
    }
}