#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "IRrecv.h"
#include "IRsend.h"
#include "IRutils.h"
#include "M5Unified.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

extern "C" void web_service_start(void);
extern "C" esp_err_t crowir_set_brightness(uint8_t brightness);
extern "C" esp_err_t crowir_clear_all_buttons(void);
extern "C" esp_err_t crowir_start_wps(void);
extern "C" uint8_t crowir_get_webhook_count(void);
extern "C" esp_err_t crowir_get_webhook_name(uint8_t id, char *name, size_t size);
extern "C" esp_err_t crowir_send_webhook(uint8_t id);
extern "C" bool crowir_get_ap_enabled(void);
extern "C" esp_err_t crowir_set_ap_enabled(bool enabled);

namespace {

constexpr gpio_num_t IR_RECEIVE_PIN = GPIO_NUM_42;
constexpr gpio_num_t IR_SEND_PIN = GPIO_NUM_46;
constexpr size_t IR_CAPTURE_BUFFER_SIZE = 2048;
constexpr size_t MAX_RAW_TIMINGS = 1600;
constexpr uint8_t MAX_COMMANDS = 16;
constexpr uint8_t IR_CAPTURE_TIMEOUT_MS = 90;
constexpr uint8_t DEFAULT_DISPLAY_BRIGHTNESS = 180;

constexpr uint16_t COLOR_BG = 0x0841;
constexpr uint16_t COLOR_CARD = 0x10A2;
constexpr uint16_t COLOR_ACCENT = 0x2DDF;
constexpr uint16_t COLOR_TEXT = 0xFFFF;
constexpr uint16_t COLOR_MUTED = 0x9CF3;
constexpr uint16_t COLOR_GREEN = 0x5FEA;
constexpr uint16_t COLOR_ORANGE = 0xFD20;

enum class Screen { Home, SendList, Settings, WebhookList, ConfirmClear, Message };

struct StoredCommand {
    uint16_t frequency_hz;
    uint16_t timing_count;
    uint16_t timings[MAX_RAW_TIMINGS];
};

constexpr size_t STORED_HEADER_SIZE = offsetof(StoredCommand, timings);

Screen screen = Screen::Home;
uint8_t selected_action = 0;
uint8_t command_count = 0;
uint8_t selected_command = 0;
uint8_t selected_setting = 0;
uint8_t selected_webhook = 0;
volatile bool web_capture_busy = false;
bool send_feedback_visible = false;
TickType_t send_feedback_until = 0;
uint8_t send_feedback_command = 0;

IRrecv ir_receiver(
    IR_RECEIVE_PIN,
    IR_CAPTURE_BUFFER_SIZE,
    IR_CAPTURE_TIMEOUT_MS,
    true
);
IRsend ir_sender(IR_SEND_PIN);
decode_results ir_result;
StoredCommand stored_command{};

void draw_header(const char *subtitle)
{
    auto &display = M5.Display;
    display.setTextSize(1);
    display.fillScreen(COLOR_BG);
    display.fillRect(0, 0, 240, 27, COLOR_CARD);
    display.setTextColor(COLOR_ACCENT);
    display.drawString("CrowIR", 8, 4);
    display.setTextColor(COLOR_MUTED);
    display.drawString(subtitle, 54, 5);
    char status[24] = {};
    std::time_t now = std::time(nullptr);
    if (now > 1735689600) {
        std::tm local{};
        localtime_r(&now, &local);
        std::snprintf(status, sizeof(status), "%d%% %02d:%02d",
                      static_cast<int>(M5.Power.getBatteryLevel()), local.tm_hour, local.tm_min);
    } else {
        std::snprintf(status, sizeof(status), "%d%% --:--",
                      static_cast<int>(M5.Power.getBatteryLevel()));
    }
    display.setTextColor(COLOR_TEXT);
    display.drawRightString(status, 234, 5);
    display.drawFastHLine(8, 29, 224, COLOR_ACCENT);
}

void draw_home()
{
    screen = Screen::Home;
    draw_header("MENU PRINCIPAL");
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(COLOR_MUTED);
    M5.Display.drawString("A: abrir     B: proximo", 10, 32);
    const char *items[] = {"Ler/gravar IR", "Enviar IR", "Webhook", "Configuracao"};
    for (size_t index = 0; index < 4; ++index) {
        const int y = 46 + static_cast<int>(index) * 21;
        const bool selected = index == selected_action;
        if (selected) M5.Display.fillRoundRect(7, y - 1, 226, 20, 3, COLOR_CARD);
        M5.Display.setTextSize(2);
        M5.Display.setTextColor(selected ? COLOR_ACCENT : COLOR_TEXT);
        M5.Display.drawString(selected ? ">" : " ", 10, y);
        M5.Display.drawString(items[index], 29, y);
    }
}

void draw_send_list()
{
    screen = Screen::SendList;
    draw_header("ENVIAR IR");
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(COLOR_MUTED);
    const size_t total = static_cast<size_t>(command_count) + 1;
    if (selected_command >= total) selected_command = 0;
    M5.Display.drawString("A: enviar   B: proximo", 10, 32);
    if (selected_command >= command_count) {
        M5.Display.setTextSize(2);
        M5.Display.setTextColor(COLOR_ACCENT);
        M5.Display.drawCentreString("< Voltar", 120, 72);
        return;
    }

    char label[40] = {};
    char hex[520] = {};
    char name_key[8], hex_key[8];
    std::snprintf(name_key, sizeof(name_key), "n%u", static_cast<unsigned>(selected_command));
    std::snprintf(hex_key, sizeof(hex_key), "h%u", static_cast<unsigned>(selected_command));
    nvs_handle_t h;
    if (nvs_open("ir_codes", NVS_READONLY, &h) == ESP_OK) {
        size_t length = sizeof(label);
        if (nvs_get_str(h, name_key, label, &length) != ESP_OK)
            std::snprintf(label, sizeof(label), "Comando %u", static_cast<unsigned>(selected_command + 1));
        length = sizeof(hex);
        nvs_get_str(h, hex_key, hex, &length);
        nvs_close(h);
    } else {
        std::snprintf(label, sizeof(label), "Comando %u", static_cast<unsigned>(selected_command + 1));
    }
    if (std::strlen(label) > 18) { label[17] = '~'; label[18] = '\0'; }

    M5.Display.fillRoundRect(7, 46, 226, 27, 4, COLOR_CARD);
    M5.Display.setTextSize(2);
    const bool show_sent = send_feedback_visible && send_feedback_command == selected_command;
    M5.Display.setTextColor(show_sent ? COLOR_GREEN : COLOR_ACCENT);
    M5.Display.drawCentreString(show_sent ? "Enviado!" : label, 120, 50);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(COLOR_MUTED);
    char counter[24];
    std::snprintf(counter, sizeof(counter), "%u de %u", static_cast<unsigned>(selected_command + 1),
                  static_cast<unsigned>(command_count));
    M5.Display.drawRightString(counter, 230, 33);
    M5.Display.drawString("CODIGO HEX:", 10, 77);
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(COLOR_TEXT);
    if (hex[0]) {
        constexpr size_t CHARS_PER_LINE = 19;
        for (size_t line_index = 0; line_index < 3; ++line_index) {
            char line[CHARS_PER_LINE + 1] = {};
            const size_t offset = line_index * CHARS_PER_LINE;
            if (offset >= std::strlen(hex)) break;
            std::snprintf(line, sizeof(line), "%.*s", static_cast<int>(CHARS_PER_LINE), hex + offset);
            M5.Display.drawString(line, 10, 87 + static_cast<int>(line_index) * 15);
        }
        if (std::strlen(hex) > CHARS_PER_LINE * 3) {
            M5.Display.setTextSize(1);
            M5.Display.setTextColor(COLOR_MUTED);
            M5.Display.drawRightString("HEX completo na pagina web", 230, 122);
        }
    } else {
        M5.Display.setTextSize(1);
        M5.Display.drawString("Codigo indisponivel", 10, 94);
    }
}

void draw_settings()
{
    screen = Screen::Settings;
    draw_header("CONFIGURACAO");
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(COLOR_MUTED);
    char brightness[32];
    std::snprintf(brightness, sizeof(brightness), "Brilho: %u", M5.Display.getBrightness());
    char ap_status[32];
    std::snprintf(ap_status, sizeof(ap_status), "Wi-Fi AP: %s",
                  crowir_get_ap_enabled() ? "Ligado" : "Desligado");
    const char *items[] = {brightness, "WPS / conectar", ap_status,
                           "Apagar botoes", "< Voltar"};
    M5.Display.drawString("A: escolher  B: proximo", 10, 32);
    constexpr size_t VISIBLE_ITEMS = 3;
    const size_t first = selected_setting >= VISIBLE_ITEMS ? selected_setting - (VISIBLE_ITEMS - 1) : 0;
    size_t end = first + VISIBLE_ITEMS;
    if (end > 5) end = 5;
    for (size_t i = first; i < end; ++i) {
        const int y = 49 + static_cast<int>(i - first) * 26;
        if (i == selected_setting) M5.Display.fillRoundRect(7, y - 2, 226, 24, 4, COLOR_CARD);
        M5.Display.setTextSize(2);
        M5.Display.setTextColor(i == selected_setting ? COLOR_ACCENT : COLOR_TEXT);
        M5.Display.drawString(i == selected_setting ? ">" : " ", 10, y);
        M5.Display.drawString(items[i], 30, y);
    }
}

void draw_webhooks()
{
    screen = Screen::WebhookList;
    draw_header("WEBHOOK");
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(COLOR_MUTED);
    M5.Display.drawString("A: executar  B: proximo",10,33);
    uint8_t count=crowir_get_webhook_count();
    uint8_t total=static_cast<uint8_t>(count+1);
    if(selected_webhook>=total)selected_webhook=0;
    size_t first=selected_webhook>=4?selected_webhook-3:0;
    size_t end=first+4;if(end>total)end=total;
    for(size_t i=first;i<end;i++){
        int y=49+static_cast<int>(i-first)*19;
        bool selected=i==selected_webhook;
        char name[40];
        if(i==count)std::snprintf(name,sizeof(name),"< Voltar");
        else if(crowir_get_webhook_name(static_cast<uint8_t>(i),name,sizeof(name))!=ESP_OK)std::snprintf(name,sizeof(name),"Webhook %u",static_cast<unsigned>(i));
        if(selected)M5.Display.fillRoundRect(8,y-1,224,18,3,COLOR_CARD);
        M5.Display.setTextColor(selected?COLOR_ACCENT:COLOR_TEXT);
        M5.Display.drawString(selected?">":" ",12,y);
        M5.Display.drawString(name,27,y);
    }
}

void draw_clear_confirmation()
{
    screen=Screen::ConfirmClear;
    draw_header("CONFIRMAR");
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(COLOR_TEXT);
    M5.Display.drawCentreString("Apagar comandos IR e",120,46);
    M5.Display.drawCentreString("todos os webhooks?",120,63);
    M5.Display.setTextColor(COLOR_ORANGE);
    M5.Display.drawCentreString("A: apagar   B: cancelar",120,91);
}

void draw_message(const char *title, const char *body, uint16_t color)
{
    screen = Screen::Message;
    draw_header("STATUS");
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(color);
    M5.Display.drawCentreString(title, 120, 42);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(COLOR_TEXT);
    M5.Display.drawCentreString(body, 120, 78);
}

void draw_capture_preview(const char *hex)
{
    draw_header("LEITURA IR");
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(COLOR_GREEN);
    M5.Display.drawCentreString("Sinal lido", 120, 34);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(COLOR_TEXT);
    if (hex && hex[0]) {
        char line[41] = {};
        for (size_t i = 0; i < 3; ++i) {
            std::snprintf(line, sizeof(line), "%.*s", 38,
                          hex + (i * 38 < std::strlen(hex) ? i * 38 : std::strlen(hex)));
            if (!line[0]) break;
            M5.Display.drawCentreString(line, 120, 61 + static_cast<int>(i) * 12);
        }
        if (std::strlen(hex) > 114) M5.Display.drawCentreString("... codigo completo na pagina web", 120, 96);
    } else {
        M5.Display.drawCentreString("Sem HEX decodificado", 120, 67);
        M5.Display.drawCentreString("Sinal bruto pode ser salvo", 120, 81);
    }
    M5.Display.setTextColor(COLOR_ORANGE);
    M5.Display.drawCentreString("A: salvar   B: ler novamente", 120, 111);
}

void wait_for_button()
{
    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed() || M5.BtnB.wasPressed()) return;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

bool load_command_count()
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("ir_codes", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        command_count = 0;
        return true;
    }
    if (err != ESP_OK) return false;

    err = nvs_get_u8(handle, "count", &command_count);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        command_count = 0;
        return true;
    }
    if (err != ESP_OK || command_count > MAX_COMMANDS) return false;
    return true;
}

void make_command_key(uint8_t index, char *key, size_t key_size)
{
    std::snprintf(key, key_size, "c%u", static_cast<unsigned>(index));
}

void save_command_hex(uint8_t index)
{
    const String hex = resultToHexidecimal(&ir_result);
    nvs_handle_t handle;
    if (nvs_open("ir_codes", NVS_READWRITE, &handle) != ESP_OK) return;
    char key[8];
    std::snprintf(key, sizeof(key), "h%u", static_cast<unsigned>(index));
    if (nvs_set_str(handle, key, hex.c_str()) == ESP_OK) nvs_commit(handle);
    nvs_close(handle);
}

esp_err_t save_command(uint8_t index, const StoredCommand &command)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("ir_codes", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;

    char key[8];
    make_command_key(index, key, sizeof(key));
    const size_t blob_size = STORED_HEADER_SIZE +
        static_cast<size_t>(command.timing_count) * sizeof(command.timings[0]);
    err = nvs_set_blob(handle, key, &command, blob_size);
    if (err == ESP_OK) err = nvs_set_u8(handle, "count", index + 1);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t load_command(uint8_t index, StoredCommand *command)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("ir_codes", NVS_READONLY, &handle);
    if (err != ESP_OK) return err;

    char key[8];
    make_command_key(index, key, sizeof(key));
    size_t blob_size = sizeof(*command);
    err = nvs_get_blob(handle, key, command, &blob_size);
    nvs_close(handle);
    if (err != ESP_OK) return err;
    if (blob_size < STORED_HEADER_SIZE ||
        command->timing_count == 0 ||
        command->timing_count > MAX_RAW_TIMINGS ||
        blob_size != STORED_HEADER_SIZE +
            static_cast<size_t>(command->timing_count) * sizeof(command->timings[0])) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

void learn_command()
{
    if (web_capture_busy) {
        draw_message("Leitura ativa", "Use a pagina web", COLOR_ORANGE);
        wait_for_button();
        draw_home();
        return;
    }
    if (command_count >= MAX_COMMANDS) {
        draw_message("Memoria cheia", "Limite de 16 sinais", COLOR_ORANGE);
        wait_for_button();
        draw_home();
        return;
    }

    char label[16];
    std::snprintf(label, sizeof(label), "Com%u", static_cast<unsigned>(command_count));
    draw_message("Aguardando IR", label, COLOR_ORANGE);
    std::printf("\nAguardando comando para ler %s (RX GPIO %d)\n",
                label, static_cast<int>(IR_RECEIVE_PIN));

    ir_receiver.resume();
    while (true) {
        if (!ir_receiver.decode(&ir_result)) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (ir_result.overflow || ir_result.rawlen < 20) {
            std::printf("Captura incompleta ignorada: rawlen=%u overflow=%s\n",
                        static_cast<unsigned>(ir_result.rawlen),
                        ir_result.overflow ? "sim" : "nao");
            continue;
        }

        const size_t timing_count = static_cast<size_t>(ir_result.rawlen - 1);
        if (timing_count > MAX_RAW_TIMINGS) {
            ir_receiver.pause();
            draw_message("Sinal muito longo", "Nao cabe na memoria", COLOR_ORANGE);
            wait_for_button();
            ir_receiver.resume();
            draw_home();
            return;
        }

        stored_command = {};
        stored_command.frequency_hz = 38000;
        stored_command.timing_count = static_cast<uint16_t>(timing_count);
        for (size_t i = 0; i < timing_count; ++i) {
            const uint32_t duration_us =
                static_cast<uint32_t>(ir_result.rawbuf[i + 1]) * kRawTick;
            stored_command.timings[i] = static_cast<uint16_t>(
                duration_us > UINT16_MAX ? UINT16_MAX : duration_us
            );
        }

        ir_receiver.pause();
        const String hex = resultToHexidecimal(&ir_result);
        draw_capture_preview(hex.c_str());
        while (true) {
            M5.update();
            if (M5.BtnB.wasPressed()) {
                draw_message("Aguardando IR", "Aponte e aperte o botao", COLOR_ORANGE);
                ir_receiver.resume();
                break;
            }
            if (M5.BtnA.wasPressed()) {
                const uint8_t saved_index = command_count;
                esp_err_t err = save_command(saved_index, stored_command);
                if (err == ESP_OK) {
                    save_command_hex(saved_index);
                    ++command_count;
                    std::snprintf(label, sizeof(label), "Com%u", static_cast<unsigned>(saved_index));
                    draw_message("Gravado!", label, COLOR_GREEN);
                    std::printf("Gravado %s: %u tempos brutos\n", label,
                                static_cast<unsigned>(timing_count));
                } else {
                    draw_message("Falha ao gravar", esp_err_to_name(err), COLOR_ORANGE);
                    std::printf("NVS ao gravar IR: %s\n", esp_err_to_name(err));
                }
                wait_for_button();
                draw_home();
                return;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

void send_selected_command()
{
    if (selected_command >= command_count) {
        draw_home();
        return;
    }

    const uint8_t index = selected_command;
    char label[16];
    std::snprintf(label, sizeof(label), "Com%u", static_cast<unsigned>(index));
    esp_err_t err = load_command(index, &stored_command);
    if (err == ESP_OK) {
        ir_sender.sendRaw(
            stored_command.timings,
            stored_command.timing_count,
            stored_command.frequency_hz
        );
        send_feedback_command = index;
        send_feedback_visible = true;
        send_feedback_until = xTaskGetTickCount() + pdMS_TO_TICKS(900);
        std::printf("Enviado %s\n", label);
    } else {
        draw_message("Falha ao enviar", esp_err_to_name(err), COLOR_ORANGE);
        std::printf("NVS ao enviar IR: %s\n", esp_err_to_name(err));
        wait_for_button();
    }

    draw_send_list();
}

void handle_ui()
{
    M5.update();
    if (screen == Screen::SendList && send_feedback_visible &&
        static_cast<int32_t>(xTaskGetTickCount() - send_feedback_until) >= 0) {
        send_feedback_visible = false;
        draw_send_list();
    }
    if (screen == Screen::Home) {
        if (M5.BtnB.wasPressed()) {
            selected_action = static_cast<uint8_t>((selected_action + 1) % 4);
            draw_home();
        }
        if (M5.BtnA.wasPressed()) {
            if (selected_action == 0) {
                learn_command();
            } else if (selected_action == 1) {
                selected_command = 0;
                draw_send_list();
            } else if (selected_action == 2) {
                selected_webhook = 0;
                draw_webhooks();
            } else {
                selected_setting = 0;
                draw_settings();
            }
        }
    } else if (screen == Screen::SendList) {
        if (M5.BtnB.wasPressed()) {
            selected_command = static_cast<uint8_t>((selected_command + 1) % (command_count + 1));
            draw_send_list();
        }
        if (M5.BtnA.wasPressed()) {
            if (selected_command >= command_count) {
                draw_home();
            } else {
                send_selected_command();
            }
        }
    } else if (screen == Screen::Settings) {
        if (M5.BtnB.wasPressed()) {
            selected_setting = static_cast<uint8_t>((selected_setting + 1) % 5);
            draw_settings();
        }
        if (M5.BtnA.wasPressed()) {
            if (selected_setting == 0) {
                uint8_t brightness = M5.Display.getBrightness();
                brightness = brightness >= 240 ? 32 : static_cast<uint8_t>(brightness + 32);
                esp_err_t err = crowir_set_brightness(brightness);
                draw_settings();
                if (err != ESP_OK) {
                    draw_message("Falha no brilho", esp_err_to_name(err), COLOR_ORANGE);
                    wait_for_button();
                    draw_settings();
                }
            } else if (selected_setting == 1) {
                esp_err_t err = crowir_start_wps();
                draw_message(err == ESP_OK ? "WPS iniciado" : "Falha no WPS",
                             err == ESP_OK ? "Aperte WPS no roteador" : esp_err_to_name(err),
                             err == ESP_OK ? COLOR_GREEN : COLOR_ORANGE);
                wait_for_button();
                draw_settings();
            } else if (selected_setting == 2) {
                esp_err_t err = crowir_set_ap_enabled(!crowir_get_ap_enabled());
                draw_message(err == ESP_OK ? "Wi-Fi AP alterado" : "Falha no Wi-Fi",
                             err == ESP_OK
                                 ? (crowir_get_ap_enabled() ? "Ponto de acesso ligado" : "Acesso desligado; A reativa")
                                 : esp_err_to_name(err),
                             err == ESP_OK ? COLOR_GREEN : COLOR_ORANGE);
                wait_for_button();
                draw_settings();
            } else if (selected_setting == 3) {
                draw_clear_confirmation();
            } else {
                draw_home();
            }
        }
    } else if (screen == Screen::WebhookList) {
        const uint8_t total = static_cast<uint8_t>(crowir_get_webhook_count() + 1);
        if (M5.BtnB.wasPressed()) {
            selected_webhook = static_cast<uint8_t>((selected_webhook + 1) % total);
            draw_webhooks();
        }
        if (M5.BtnA.wasPressed()) {
            const uint8_t count = crowir_get_webhook_count();
            if (selected_webhook >= count) {
                draw_home();
            } else {
                esp_err_t err = crowir_send_webhook(selected_webhook);
                draw_message(err == ESP_OK ? "Webhook enviado" : "Falha no webhook",
                             err == ESP_OK ? "" : esp_err_to_name(err),
                             err == ESP_OK ? COLOR_GREEN : COLOR_ORANGE);
                wait_for_button();
                draw_webhooks();
            }
        }
    } else if (screen == Screen::ConfirmClear) {
        if (M5.BtnB.wasPressed()) {
            draw_settings();
        } else if (M5.BtnA.wasPressed()) {
            esp_err_t err = crowir_clear_all_buttons();
            if (err == ESP_OK) command_count = 0;
            draw_message(err == ESP_OK ? "Tudo apagado" : "Falha ao apagar",
                         err == ESP_OK ? "IR e webhooks removidos" : esp_err_to_name(err),
                         err == ESP_OK ? COLOR_GREEN : COLOR_ORANGE);
            wait_for_button();
            draw_settings();
        }
    }
}

} // namespace

extern "C" bool web_learn_start(const char *name, const char *group)
{
    if (web_capture_busy || command_count >= MAX_COMMANDS || !name || !group) return false;
    web_capture_busy = true;
    struct LearnArgs { char name[40]; char group[40]; };
    auto *args = new (std::nothrow) LearnArgs{};
    if (!args) { web_capture_busy = false; return false; }
    std::snprintf(args->name, sizeof(args->name), "%s", name);
    std::snprintf(args->group, sizeof(args->group), "%s", group);
    auto worker = [](void *arg) {
        auto *a = static_cast<LearnArgs *>(arg);
        ir_receiver.resume();
        const TickType_t started = xTaskGetTickCount();
        StoredCommand captured{};
        bool success = false;
        while (xTaskGetTickCount() - started < pdMS_TO_TICKS(15000)) {
            if (!ir_receiver.decode(&ir_result)) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
            if (ir_result.overflow || ir_result.rawlen < 20) continue;
            const size_t count = static_cast<size_t>(ir_result.rawlen - 1);
            if (count > MAX_RAW_TIMINGS) continue;
            captured.frequency_hz = 38000;
            captured.timing_count = static_cast<uint16_t>(count);
            for (size_t i=0;i<count;i++) {
                uint32_t us = static_cast<uint32_t>(ir_result.rawbuf[i+1]) * kRawTick;
                captured.timings[i] = static_cast<uint16_t>(us > UINT16_MAX ? UINT16_MAX : us);
            }
            ir_receiver.pause();
            uint8_t index = command_count;
            esp_err_t e = save_command(index, captured);
            if (e == ESP_OK) {
                nvs_handle_t h;
                if (nvs_open("ir_codes", NVS_READWRITE, &h) == ESP_OK) {
                    char key[8];
                    std::snprintf(key,sizeof(key),"n%u",index); e=nvs_set_str(h,key,a->name);
                    std::snprintf(key,sizeof(key),"g%u",index); if(e==ESP_OK)e=nvs_set_str(h,key,a->group);
                    const String hex = resultToHexidecimal(&ir_result);
                    std::snprintf(key,sizeof(key),"h%u",index); if(e==ESP_OK)e=nvs_set_str(h,key,hex.c_str());
                    if (e == ESP_OK) e = nvs_commit(h);
                    nvs_close(h);
                }
            }
            if (e == ESP_OK) { ++command_count; success=true; }
            break;
        }
        ir_receiver.resume();
        std::printf("Web IR capture %s: %s\n", success ? "saved" : "timeout/failure", a->name);
        delete a; web_capture_busy=false; vTaskDelete(nullptr);
    };
    if (xTaskCreate(worker, "web_ir_learn", 6144, args, 4, nullptr) != pdPASS) {
        delete args; web_capture_busy=false; return false;
    }
    return true;
}

extern "C" uint8_t crowir_get_brightness(void)
{
    return M5.Display.getBrightness();
}

extern "C" esp_err_t crowir_set_brightness(uint8_t brightness)
{
    if (brightness < 10) brightness = 10;
    M5.Display.setBrightness(brightness);
    nvs_handle_t handle;
    esp_err_t err = nvs_open("ui_cfg", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(handle, "brightness", brightness);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

extern "C" esp_err_t crowir_clear_all_buttons(void)
{
    if (web_capture_busy) return ESP_ERR_INVALID_STATE;
    const char *namespaces[] = {"ir_codes", "webhooks"};
    for (const char *name : namespaces) {
        nvs_handle_t handle;
        esp_err_t err = nvs_open(name, NVS_READWRITE, &handle);
        if (err == ESP_ERR_NVS_NOT_FOUND) continue;
        if (err != ESP_OK) return err;
        err = nvs_erase_all(handle);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
        if (err != ESP_OK) return err;
    }
    command_count = 0;
    selected_command = 0;
    return ESP_OK;
}

extern "C" void app_main(void)
{
    M5.begin();
    M5.Power.setExtOutput(true);
    M5.Speaker.end();
    M5.Display.setRotation(1);
    M5.Display.setBrightness(DEFAULT_DISPLAY_BRIGHTNESS);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }
    nvs_handle_t settings;
    if (nvs_open("ui_cfg", NVS_READONLY, &settings) == ESP_OK) {
        uint8_t brightness = DEFAULT_DISPLAY_BRIGHTNESS;
        if (nvs_get_u8(settings, "brightness", &brightness) != ESP_OK) {
            brightness = DEFAULT_DISPLAY_BRIGHTNESS;
        }
        M5.Display.setBrightness(brightness);
        nvs_close(settings);
    }
    if (!load_command_count()) ESP_ERROR_CHECK(ESP_FAIL);

    ir_receiver.enableIRIn(true);
    ir_sender.begin();
    web_service_start();
    std::printf("CrowIR pronto | RX=%d TX=%d | comandos=%u\n",
                static_cast<int>(IR_RECEIVE_PIN),
                static_cast<int>(IR_SEND_PIN),
                static_cast<unsigned>(command_count));
    draw_home();

    TickType_t last_status = xTaskGetTickCount();
    while (true) {
        handle_ui();
        if (xTaskGetTickCount() - last_status >= pdMS_TO_TICKS(30000)) {
            last_status = xTaskGetTickCount();
            M5.Display.fillRect(145, 0, 95, 27, COLOR_CARD);
            char status[24] = {};
            std::time_t now = std::time(nullptr);
            if (now > 1735689600) {
                std::tm local{};
                localtime_r(&now, &local);
                std::snprintf(status, sizeof(status), "%d%% %02d:%02d",
                              static_cast<int>(M5.Power.getBatteryLevel()), local.tm_hour, local.tm_min);
            } else {
                std::snprintf(status, sizeof(status), "%d%% --:--",
                              static_cast<int>(M5.Power.getBatteryLevel()));
            }
            M5.Display.setTextSize(1);
            M5.Display.setTextColor(COLOR_TEXT);
            M5.Display.drawRightString(status, 234, 5);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
