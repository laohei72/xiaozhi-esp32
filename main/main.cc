#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "reminder/reminder_storage.h"
#include "music/music_index_manager.h"
#include "music/music_index_http_server.h"
#include "tts_console.h"

#define TAG "main"

extern "C" void app_main(void)
{
    // Initialize NVS flash for WiFi configuration
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash to fix corruption");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Mount reminder storage before Application restores reminder tasks.
    if (!ReminderStorage::Initialize()) {
        ESP_LOGW(TAG, "Reminder LittleFS unavailable; legacy NVS data will be preserved");
    } else {
        if (!MusicIndexManager::Initialize()) {
            ESP_LOGW(TAG, "TF-card song index storage is unavailable");
        }
        if (!MusicIndexHttpServer::Start()) {
            ESP_LOGW(TAG, "TF-card song index upload server did not start");
        }
    }

    // Initialize and run the application
    auto& app = Application::GetInstance();
    app.Initialize();
    if (!InitializeTtsConsole(app)) {
        ESP_LOGW(TAG, "TTS serial console unavailable; continuing normal application startup");
    }
    app.Run();  // This function runs the main event loop and never returns
}
