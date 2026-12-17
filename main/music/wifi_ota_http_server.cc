#include "wifi_ota_http_server.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <new>
#include <cstdint>
#include <cstdio>

#include <esp_app_format.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace WifiOtaHttpServer {
namespace {

constexpr char kTag[] = "WifiOtaHttp";
constexpr size_t kChunkBytes = 4096;
constexpr size_t kAppDescriptionOffset =
    sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
constexpr size_t kRequiredHeaderBytes = kAppDescriptionOffset + sizeof(esp_app_desc_t);

const char kUploadPage[] = R"HTML(
<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>小智 Wi-Fi 固件升级</title>
<style>
body{font-family:system-ui,sans-serif;max-width:680px;margin:36px auto;padding:0 18px;line-height:1.65;color:#222}
main{border:1px solid #ddd;border-radius:12px;padding:22px}
button{padding:10px 18px;margin-top:16px;cursor:pointer}
button:disabled{opacity:.55;cursor:wait}
#status{white-space:pre-wrap;margin-top:16px}
progress{width:100%;height:18px;margin-top:12px}
.warning{color:#8a4b00}
</style>
</head>
<body>
<main>
<h2>小智 Wi-Fi 固件升级</h2>
<p>选择本项目构建生成的 <code>xiaozhi.bin</code>。设备只写入非运行中的 OTA 应用分区，不擦除提醒、歌曲索引、NVS 或 assets 数据。</p>
<p class="warning">升级期间请保持设备供电和 Wi-Fi 连接，不要关闭页面或重启设备。仅在可信的家庭局域网内使用，不要把升级端口映射到公网。</p>
<input id="file" type="file" accept=".bin,application/octet-stream">
<br>
<button id="upload">确认上传并升级</button>
<progress id="progress" max="100" value="0"></progress>
<div id="status">等待选择 xiaozhi.bin。</div>
</main>
<script>
const input=document.getElementById('file');
const button=document.getElementById('upload');
const status=document.getElementById('status');
const progress=document.getElementById('progress');
button.addEventListener('click',()=>{
  const file=input.files&&input.files[0];
  if(!file){status.textContent='请先选择 xiaozhi.bin';return;}
  if(!file.name.toLowerCase().endsWith('.bin')||file.size<512){status.textContent='请选择有效的 .bin 固件文件';return;}
  if(!confirm('即将升级设备固件。请确认文件是为本项目 ESP32-S3 小智板构建的 xiaozhi.bin。继续吗？'))return;
  button.disabled=true;
  input.disabled=true;
  progress.value=0;
  status.textContent='正在上传 '+file.name+'（'+file.size+' 字节）...';
  const xhr=new XMLHttpRequest();
  xhr.open('POST','/upload');
  xhr.setRequestHeader('Content-Type','application/octet-stream');
  xhr.upload.onprogress=e=>{
    if(e.lengthComputable){
      progress.value=Math.round(e.loaded/e.total*100);
      status.textContent='正在上传固件：'+progress.value+'%';
    }
  };
  xhr.onload=()=>{
    let data={};
    try{data=JSON.parse(xhr.responseText)}catch(e){}
    if(xhr.status===200&&data.status==='ok'){
      progress.value=100;
      status.textContent='固件校验通过，设备即将自动重启。\n请等待约半分钟后重新连接设备。';
    }else{
      status.textContent='升级失败：'+(data.error||('HTTP '+xhr.status));
      button.disabled=false;
      input.disabled=false;
    }
  };
  xhr.onerror=()=>{
    status.textContent='连接中断。若设备尚未重启，请检查设备状态后再尝试。';
    button.disabled=false;
    input.disabled=false;
  };
  xhr.send(file);
});
</script>
</body>
</html>
)HTML";


esp_err_t SendJson(httpd_req_t* request, const char* status_code,
                   const char* status, const char* message);

bool GetAllowedPageOrigin(httpd_req_t* request, char* origin, size_t origin_size) {
    char host[96] = {};
    if (httpd_req_get_hdr_value_str(request, "Origin", origin, origin_size) != ESP_OK ||
        httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }

    // The combined management page is served by the sibling HTTP server on port 8080.
    char* port_separator = std::strrchr(host, ':');
    if (port_separator != nullptr) {
        *port_separator = '\0';
    }

    char expected_origin[128] = {};
    // Accept both the combined management page (8080) and this standalone
    // OTA page (8081). A same-origin upload from the OTA page carries :8081.
    std::snprintf(expected_origin, sizeof(expected_origin), "http://%s:8080", host);
    if (std::strcmp(origin, expected_origin) == 0) {
        return true;
    }
    std::snprintf(expected_origin, sizeof(expected_origin), "http://%s:8081", host);
    return std::strcmp(origin, expected_origin) == 0;
}

void AddPageCorsHeaders(httpd_req_t* request, const char* origin) {
    httpd_resp_set_hdr(request, "Access-Control-Allow-Origin", origin);
    httpd_resp_set_hdr(request, "Vary", "Origin");
}

esp_err_t UploadOptionsHandler(httpd_req_t* request) {
    char origin[128] = {};
    if (!GetAllowedPageOrigin(request, origin, sizeof(origin))) {
        return SendJson(request, "403 Forbidden", "error", "不允许的网页来源");
    }

    AddPageCorsHeaders(request, origin);
    httpd_resp_set_hdr(request, "Access-Control-Allow-Methods", "POST, OPTIONS");
    httpd_resp_set_hdr(request, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_hdr(request, "Access-Control-Max-Age", "600");
    httpd_resp_set_status(request, "204 No Content");
    return httpd_resp_send(request, "", 0);
}

esp_err_t SendJson(httpd_req_t* request, const char* status_code,
                   const char* status, const char* message = nullptr) {
    char body[256] = {};
    if (message == nullptr) {
        std::snprintf(body, sizeof(body), "{\"status\":\"%s\"}", status);
    } else {
        std::snprintf(body, sizeof(body), "{\"status\":\"%s\",\"error\":\"%s\"}",
                      status, message);
    }
    char origin[128] = {};
    if (GetAllowedPageOrigin(request, origin, sizeof(origin))) {
        AddPageCorsHeaders(request, origin);
    }
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_status(request, status_code);
    return httpd_resp_sendstr(request, body);
}

esp_err_t UploadPageHandler(httpd_req_t* request) {
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, kUploadPage, HTTPD_RESP_USE_STRLEN);
}

void DelayedRestartTask(void* /*argument*/) {
    // Let the HTTP handler return and the server finish the response before rebooting.
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP_LOGI(kTag, "Restarting after successful OTA response");
    esp_restart();
}

esp_err_t FirmwareUploadHandler(httpd_req_t* request) {
    char origin[128] = {};
    if (httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) == ESP_OK) {
        char allowed_origin[128] = {};
        if (!GetAllowedPageOrigin(request, allowed_origin, sizeof(allowed_origin))) {
            return SendJson(request, "403 Forbidden", "error", "不允许的网页来源");
        }
        AddPageCorsHeaders(request, allowed_origin);
    }
    if (request->content_len < static_cast<int>(kRequiredHeaderBytes)) {
        return SendJson(request, "400 Bad Request", "error", "固件文件太小或上传内容不完整");
    }

    const esp_partition_t* update_partition = esp_ota_get_next_update_partition(nullptr);
    if (update_partition == nullptr) {
        ESP_LOGE(kTag, "No inactive OTA application partition is available");
        return SendJson(request, "500 Internal Server Error", "error", "没有可用的 OTA 升级分区");
    }

    const size_t image_size = static_cast<size_t>(request->content_len);
    if (image_size > update_partition->size) {
        ESP_LOGW(kTag, "Firmware image too large: %u > %u",
                 static_cast<unsigned>(image_size),
                 static_cast<unsigned>(update_partition->size));
        return SendJson(request, "413 Payload Too Large", "error", "固件超过 OTA 分区容量");
    }

    // Read and validate the image header and app descriptor before erasing the inactive slot.
    std::array<uint8_t, kRequiredHeaderBytes> header{};
    size_t header_received = 0;
    while (header_received < header.size()) {
        const int received = httpd_req_recv(
            request, reinterpret_cast<char*>(header.data() + header_received),
            header.size() - header_received);
        if (received <= 0) {
            ESP_LOGW(kTag, "Firmware upload ended before the image header was complete");
            return SendJson(request, "400 Bad Request", "error", "固件头部接收不完整，未写入 Flash");
        }
        header_received += static_cast<size_t>(received);
    }

    if (header[0] != 0xE9) {
        return SendJson(request, "400 Bad Request", "error", "文件不是有效的 ESP-IDF 固件镜像");
    }

    esp_app_desc_t app_description{};
    std::memcpy(&app_description, header.data() + kAppDescriptionOffset,
                sizeof(app_description));
    if (std::strncmp(app_description.project_name, "xiaozhi",
                     sizeof(app_description.project_name)) != 0) {
        ESP_LOGW(kTag, "Rejected firmware project: %s", app_description.project_name);
        return SendJson(request, "400 Bad Request", "error", "固件项目不匹配，请选择本项目生成的 xiaozhi.bin");
    }

    // Keep the transfer buffer on the heap; a 4 KiB local array exceeds the
    // firmware's 1.5 KiB per-function stack-frame warning threshold.
    std::unique_ptr<std::array<uint8_t, kChunkBytes>> buffer(
        new (std::nothrow) std::array<uint8_t, kChunkBytes>());
    if (buffer == nullptr) {
        return SendJson(request, "500 Internal Server Error", "error", "内存不足，无法分配上传缓冲区");
    }

    esp_ota_handle_t ota_handle = 0;
    esp_err_t error = esp_ota_begin(update_partition, image_size, &ota_handle);
    if (error != ESP_OK) {
        ESP_LOGE(kTag, "esp_ota_begin failed: %s", esp_err_to_name(error));
        return SendJson(request, "500 Internal Server Error", "error", "无法开始写入 OTA 分区");
    }

    size_t written = 0;
    error = esp_ota_write(ota_handle, header.data(), header.size());
    if (error != ESP_OK) {
        ESP_LOGE(kTag, "Failed writing firmware header: %s", esp_err_to_name(error));
        esp_ota_abort(ota_handle);
        return SendJson(request, "500 Internal Server Error", "error", "写入固件头部失败");
    }
    written = header.size();

    while (written < image_size) {
        const size_t wanted = std::min(buffer->size(), image_size - written);
        const int received = httpd_req_recv(request, reinterpret_cast<char*>(buffer->data()), wanted);
        if (received <= 0) {
            ESP_LOGW(kTag, "Firmware upload interrupted at %u/%u bytes",
                     static_cast<unsigned>(written), static_cast<unsigned>(image_size));
            esp_ota_abort(ota_handle);
            return SendJson(request, "400 Bad Request", "error", "上传中断，旧固件保持不变");
        }

        error = esp_ota_write(ota_handle, buffer->data(), static_cast<size_t>(received));
        if (error != ESP_OK) {
            ESP_LOGE(kTag, "esp_ota_write failed at %u bytes: %s",
                     static_cast<unsigned>(written), esp_err_to_name(error));
            esp_ota_abort(ota_handle);
            return SendJson(request, "500 Internal Server Error", "error", "固件写入失败，旧固件保持不变");
        }
        written += static_cast<size_t>(received);
    }

    error = esp_ota_end(ota_handle);
    if (error != ESP_OK) {
        ESP_LOGE(kTag, "Firmware image validation failed: %s", esp_err_to_name(error));
        return SendJson(request, "400 Bad Request", "error", "固件完整性校验失败，未切换启动分区");
    }

    error = esp_ota_set_boot_partition(update_partition);
    if (error != ESP_OK) {
        ESP_LOGE(kTag, "Failed to select new boot partition: %s", esp_err_to_name(error));
        return SendJson(request, "500 Internal Server Error", "error", "设置新启动分区失败");
    }

    ESP_LOGI(kTag, "Firmware upload validated: version=%s size=%u partition=%s",
             app_description.version, static_cast<unsigned>(image_size),
             update_partition->label);
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    const esp_err_t response_error =
        httpd_resp_sendstr(request, "{\"status\":\"ok\"}");
    if (response_error == ESP_OK) {
        ESP_LOGI(kTag, "OTA success response handed to HTTP server");
    } else {
        ESP_LOGW(kTag, "OTA success response send failed: %s",
                 esp_err_to_name(response_error));
    }

    // Return from the HTTP handler first so esp_http_server can complete the
    // response and release the request socket. Reboot from a separate task.
    if (xTaskCreate(DelayedRestartTask, "ota_restart", 2048, nullptr,
                    tskIDLE_PRIORITY + 1, nullptr) != pdPASS) {
        ESP_LOGE(kTag, "Failed to create OTA restart task; using delayed fallback");
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
    }
    return ESP_OK;
}

}  // namespace

bool Start() {
    static httpd_handle_t server = nullptr;
    if (server != nullptr) {
        return true;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8081;
    config.ctrl_port = 32769;  // The song-index server uses the default control port.
    config.max_uri_handlers = 3;
    config.max_open_sockets = 2;
    config.stack_size = 8192;
    config.recv_wait_timeout = 60;
    config.send_wait_timeout = 10;

    const esp_err_t start_error = httpd_start(&server, &config);
    if (start_error != ESP_OK) {
        ESP_LOGE(kTag, "Failed to start local firmware OTA server: %s",
                 esp_err_to_name(start_error));
        server = nullptr;
        return false;
    }

    httpd_uri_t page = {};
    page.uri = "/";
    page.method = HTTP_GET;
    page.handler = UploadPageHandler;

    httpd_uri_t upload = {};
    upload.uri = "/upload";
    upload.method = HTTP_POST;
    upload.handler = FirmwareUploadHandler;

    httpd_uri_t upload_options = {};
    upload_options.uri = "/upload";
    upload_options.method = HTTP_OPTIONS;
    upload_options.handler = UploadOptionsHandler;

    if (httpd_register_uri_handler(server, &page) != ESP_OK ||
        httpd_register_uri_handler(server, &upload) != ESP_OK ||
        httpd_register_uri_handler(server, &upload_options) != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register local firmware OTA routes");
        httpd_stop(server);
        server = nullptr;
        return false;
    }

    ESP_LOGI(kTag, "Local Wi-Fi firmware OTA page listening on HTTP port %u",
             static_cast<unsigned>(config.server_port));
    return true;
}

}  // namespace WifiOtaHttpServer
