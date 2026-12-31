#include "wifi_ota_http_server.h"
#include "build_metadata.h"
#include "device_management_http_service.h"

#include <mutex>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <new>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>

#include <esp_app_format.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace WifiOtaHttpServer {
namespace {

constexpr char kTag[] = "WifiOtaHttp";
httpd_handle_t g_server = nullptr;
std::mutex g_server_mutex;
constexpr size_t kChunkBytes = 4096;
constexpr size_t kAppDescriptionOffset =
    sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
constexpr size_t kRequiredHeaderBytes = kAppDescriptionOffset + sizeof(esp_app_desc_t);

size_t BoundedStringLength(const char* value, size_t capacity) {
    const char* end = static_cast<const char*>(std::memchr(value, '\0', capacity));
    return end == nullptr ? capacity : static_cast<size_t>(end - value);
}

bool IsSafeFirmwareVersion(const char* value, size_t capacity) {
    const size_t length = BoundedStringLength(value, capacity);
    return length > 0 && length < capacity &&
        std::all_of(value, value + length, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                   (c >= 'a' && c <= 'z') || c == '.' || c == '-' ||
                   c == '_' || c == '+';
        });
}

bool ReadBuildMetadata(const esp_partition_t* partition, size_t image_size,
                       XiaozhiBuildMetadata& metadata) {
    if (partition == nullptr) return false;
    const size_t scan_size = std::min<size_t>(image_size, static_cast<size_t>(partition->size));
    constexpr size_t kScanChunkBytes = 4096;
    using ScanBuffer = std::array<uint8_t, kScanChunkBytes + XIAOZHI_BUILD_META_MAGIC_SIZE - 1>;
    std::unique_ptr<ScanBuffer> buffer(new (std::nothrow) ScanBuffer{});
    if (buffer == nullptr) return false;
    size_t carry = 0;
    size_t offset = 0;

    while (offset < scan_size) {
        const size_t amount = std::min(kScanChunkBytes, scan_size - offset);
        if (esp_partition_read(partition, offset, buffer->data() + carry, amount) != ESP_OK) {
            ESP_LOGW(kTag, "Failed reading project build metadata at offset %u",
                     static_cast<unsigned>(offset));
            return false;
        }
        const size_t total = carry + amount;
        for (size_t i = 0; i + XIAOZHI_BUILD_META_MAGIC_SIZE <= total; ++i) {
            if (std::memcmp(buffer->data() + i, XIAOZHI_BUILD_META_MAGIC,
                            XIAOZHI_BUILD_META_MAGIC_SIZE) != 0) continue;
            const size_t record_offset = offset - carry + i;
            if (record_offset + sizeof(XiaozhiBuildMetadata) > scan_size) continue;
            XiaozhiBuildMetadata candidate{};
            if (esp_partition_read(partition, record_offset, &candidate,
                                   sizeof(candidate)) != ESP_OK) continue;
            const size_t datetime_length = BoundedStringLength(candidate.build_datetime, sizeof(candidate.build_datetime));
            const size_t commit_length = BoundedStringLength(candidate.git_commit, sizeof(candidate.git_commit));
            const bool version_safe = IsSafeFirmwareVersion(candidate.version,
                                                              sizeof(candidate.version));
            const bool datetime_safe = datetime_length == 19 &&
                candidate.build_datetime[4] == '-' && candidate.build_datetime[7] == '-' &&
                candidate.build_datetime[10] == ' ' && candidate.build_datetime[13] == ':' &&
                candidate.build_datetime[16] == ':' &&
                std::all_of(candidate.build_datetime, candidate.build_datetime + datetime_length,
                    [](char c) {
                        return (c >= '0' && c <= '9') || c == '-' || c == ' ' || c == ':';
                    });
            const bool commit_safe =
                (commit_length == 12 &&
                 std::all_of(candidate.git_commit, candidate.git_commit + commit_length,
                    [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) ||
                (commit_length == 7 && std::memcmp(candidate.git_commit, "unknown", 7) == 0);
            const bool valid =
                std::memcmp(candidate.magic, XIAOZHI_BUILD_META_MAGIC,
                            XIAOZHI_BUILD_META_MAGIC_SIZE) == 0 &&
                candidate.format == 1 && version_safe && datetime_safe && commit_safe;
            if (valid) {
                metadata = candidate;
                return true;
            }
        }
        carry = std::min<size_t>(total, static_cast<size_t>(XIAOZHI_BUILD_META_MAGIC_SIZE - 1));
        if (carry > 0) {
            std::memmove(buffer->data(), buffer->data() + total - carry, carry);
        }
        offset += amount;
    }
    return false;
}

std::string FormatUtc8Time(uint64_t epoch) {
    if (epoch <= 1700000000ULL) return "时间未同步";
    const time_t adjusted = static_cast<time_t>(epoch + 8ULL * 3600ULL);
    struct tm time_info {};
    char text[24] = {};
    if (gmtime_r(&adjusted, &time_info) == nullptr) return "时间不可用";
    std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &time_info);
    return std::string(text) + " (UTC+8)";
}

uint64_t ReadLastUploadEpoch() {
    nvs_handle_t handle;
    if (nvs_open("wifi_ota", NVS_READONLY, &handle) != ESP_OK) return 0;
    uint64_t epoch = 0;
    nvs_get_u64(handle, "last_upload", &epoch);
    nvs_close(handle);
    return epoch;
}

void SaveLastUploadEpoch(uint64_t epoch) {
    nvs_handle_t handle;
    if (nvs_open("wifi_ota", NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGW(kTag, "Unable to open NVS to save OTA upload time");
        return;
    }
    const esp_err_t set_error = nvs_set_u64(handle, "last_upload", epoch);
    const esp_err_t commit_error = set_error == ESP_OK ? nvs_commit(handle) : set_error;
    if (commit_error != ESP_OK) {
        ESP_LOGW(kTag, "Unable to save OTA upload time: %s", esp_err_to_name(commit_error));
    }
    nvs_close(handle);
}

void FormatSha256(const uint8_t* digest, size_t length, char output[65]) {
    output[0] = '\0';
    if (digest == nullptr || length != 32) return;
    for (size_t i = 0; i < length; ++i) {
        std::snprintf(output + i * 2, 3, "%02x", digest[i]);
    }
}

esp_err_t FirmwareInfoHandler(httpd_req_t* request) {
    DeviceManagementHttpService::NotifyActivity();
    const esp_partition_t* running_partition = esp_ota_get_running_partition();
    esp_app_desc_t app_description{};
    const bool app_valid = running_partition != nullptr &&
        esp_partition_read(running_partition, kAppDescriptionOffset,
                           &app_description, sizeof(app_description)) == ESP_OK &&
        app_description.magic_word == ESP_APP_DESC_MAGIC_WORD;
    XiaozhiBuildMetadata metadata{};
    const bool metadata_valid = running_partition != nullptr &&
        ReadBuildMetadata(running_partition, running_partition->size, metadata);
    char sha256[65] = {};
    if (app_valid) {
        FormatSha256(app_description.app_elf_sha256,
                     sizeof(app_description.app_elf_sha256), sha256);
    }
    const std::string upload_time = FormatUtc8Time(ReadLastUploadEpoch());
    char body[384] = {};
    std::snprintf(body, sizeof(body),
        "{\"status\":\"ok\",\"metadata_valid\":%s,\"version\":\"%s\","
        "\"build_datetime\":\"%s\",\"git_commit\":\"%s\","
        "\"last_upload_time\":\"%s\",\"app_sha256\":\"%s\"}",
        metadata_valid ? "true" : "false",
        metadata_valid ? metadata.version :
            (app_valid && IsSafeFirmwareVersion(app_description.version, sizeof(app_description.version))
                ? app_description.version : "unknown"),
        metadata_valid ? metadata.build_datetime : "",
        metadata_valid ? metadata.git_commit : "",
        upload_time.c_str(), sha256);
    char origin[128] = {};
    if (httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) == ESP_OK) {
        httpd_resp_set_hdr(request, "Access-Control-Allow-Origin", origin);
        httpd_resp_set_hdr(request, "Vary", "Origin");
    }
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, body);
}


const char kUploadPage[] = R"HTML(
<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>小智 Wi-Fi 固件升级</title>
<style>
:root{color-scheme:light;--bg:#f4f7fb;--card:#fff;--ink:#172033;--muted:#667085;--accent:#1769aa;--line:#dbe3ec}
*{box-sizing:border-box}
body{margin:0;padding:24px 14px;background:var(--bg);color:var(--ink);font:16px/1.6 system-ui,-apple-system,"Segoe UI",sans-serif}
main{max-width:620px;margin:6vh auto;background:var(--card);padding:24px;border:1px solid var(--line);border-radius:16px;box-shadow:0 8px 28px rgba(20,40,70,.07)}
h2{font-size:22px;margin:0 0 8px}
p{margin:8px 0;color:var(--muted)}
input[type=file]{display:block;width:100%;margin:18px 0;padding:14px;border:1px dashed #9aabba;border-radius:10px;background:#fafcff}
button{width:100%;padding:13px;border:0;border-radius:9px;background:var(--accent);color:white;font-size:16px;font-weight:600;cursor:pointer}
button:disabled{opacity:.55;cursor:not-allowed}
.progress{height:12px;background:#e8edf3;border-radius:99px;overflow:hidden;margin-top:18px}
#bar{height:100%;width:0;background:#21865b;transition:width .15s}
#status{margin-top:12px;min-height:28px;white-space:pre-wrap;overflow-wrap:anywhere}
.info{margin-top:14px;padding:14px;background:#f8fafc;border:1px solid var(--line);border-radius:10px;font-size:13px;overflow-wrap:anywhere}
.info b{display:block;margin-bottom:6px;font-size:14px}
.hash{font-family:ui-monospace,monospace;word-break:break-all;margin-top:5px}
.note{font-size:13px;border-top:1px solid var(--line);margin-top:20px;padding-top:14px;color:var(--muted)}
.warning{color:#8a4b00}
</style>
</head>
<body>
<main>
<h2>小智 Wi-Fi 固件升级</h2>
<p>选择本项目构建生成的 <code>xiaozhi.bin</code>。设备只写入非运行中的 OTA 应用分区，不擦除提醒、歌曲索引、NVS 或 assets 数据。</p>
<p class="warning">升级期间请保持设备供电和 Wi-Fi 连接，不要关闭页面或重启设备。仅在可信的家庭局域网内使用，不要把升级端口映射到公网。</p>
<div id="runningFirmwareInfo" class="info" aria-live="polite">正在读取当前运行固件信息……</div>
<input id="file" type="file" accept=".bin,application/octet-stream">
<button id="upload" type="button">确认上传并升级</button>
<div class="progress"><div id="bar"></div></div>
<div id="status" role="status">等待选择 xiaozhi.bin。</div>
<div id="uploadedFirmwareInfo" class="info" aria-live="polite" hidden></div>
<div class="note">编译时间采用本项目构建脚本生成的北京时间（UTC+8），Git Commit 为构建时的代码版本。App SHA256 读取固件镜像中的 ESP-IDF ELF 摘要。<br>升级只替换应用固件，不修改提醒、歌曲索引等 LittleFS 数据。</div>
</main>
<script>
(function(){
  const input=document.getElementById('file');
  const button=document.getElementById('upload');
  const bar=document.getElementById('bar');
  const status=document.getElementById('status');
  const running=document.getElementById('runningFirmwareInfo');
  const uploaded=document.getElementById('uploadedFirmwareInfo');
  function addLine(target,label,value){
    const line=document.createElement('div');
    line.textContent=label+'：'+(value||'未知');
    target.appendChild(line);
  }
  function showInfo(target,title,info){
    target.replaceChildren();
    const heading=document.createElement('b');
    heading.textContent=title;
    target.appendChild(heading);
    addLine(target,'软件版本',info.version);
    addLine(target,'编译时间',info.build_datetime ? info.build_datetime+' (UTC+8)' : '');
    addLine(target,'Git Commit',info.git_commit);
    if(info.upload_time!==undefined)addLine(target,'上传时间',info.upload_time);
    if(info.last_upload_time!==undefined)addLine(target,'最近上传时间',info.last_upload_time);
    const hash=document.createElement('div');
    hash.className='hash';
    hash.textContent='App SHA256：'+(info.sha256||info.app_sha256||'未知');
    target.appendChild(hash);
  }
  fetch('/firmware',{cache:'no-store'}).then(function(response){
    if(!response.ok)throw new Error('HTTP '+response.status);
    return response.json();
  }).then(function(info){
    showInfo(running,'当前运行固件信息',info);
  }).catch(function(error){
    running.textContent='当前固件信息读取失败：'+error.message;
  });
  button.addEventListener('click',function(){
    const file=input.files&&input.files[0];
    if(!file){status.textContent='请先选择 xiaozhi.bin。';return;}
    if(!file.name.toLowerCase().endsWith('.bin')||file.size<512){
      status.textContent='请选择有效的 .bin 固件文件。';return;
    }
    if(!window.confirm('即将升级设备固件。请确认文件是为本项目 ESP32-S3 小智板构建的 xiaozhi.bin。继续吗？'))return;
    button.disabled=true;
    input.disabled=true;
    bar.style.width='0%';
    uploaded.hidden=true;
    status.textContent='正在上传 '+file.name+'（'+file.size+' 字节）……';
    const xhr=new XMLHttpRequest();
    xhr.open('POST','/upload');
    xhr.setRequestHeader('Content-Type','application/octet-stream');
    xhr.upload.onprogress=function(event){
      if(event.lengthComputable){
        const percent=Math.round(event.loaded*100/event.total);
        bar.style.width=percent+'%';
        status.textContent='正在上传固件：'+percent+'%';
      }
    };
    xhr.onload=function(){
      let data={};
      try{data=JSON.parse(xhr.responseText);}catch(e){}
      if(xhr.status===200&&data.status==='ok'){
        bar.style.width='100%';
        status.textContent='固件上传并校验成功，已设置为下次启动分区。\n设备即将重启，请等待约半分钟后重新连接。';
        if(data.metadata_valid){
          uploaded.hidden=false;
          showInfo(uploaded,'待启动固件信息',data);
        }else{
          uploaded.hidden=false;
          uploaded.textContent='固件已校验并设置为下次启动分区，但未能读取项目构建信息。请在设备重启后核对串口日志。';
        }
      }else{
        status.textContent='升级失败：'+(data.error||('HTTP '+xhr.status));
        button.disabled=false;
        input.disabled=false;
      }
    };
    xhr.onerror=function(){
      status.textContent='连接中断。请等待设备重启并重新连接后，查看当前运行固件信息；不要立即重复上传。';
      button.disabled=false;
      input.disabled=false;
    };
    xhr.send(file);
  });
})();
</script>
</body>
</html>
)HTML";


esp_err_t SendJson(httpd_req_t* request, const char* status_code,
                   const char* status, const char* message);

void AddPageCorsHeaders(httpd_req_t* request, const char* origin) {
    httpd_resp_set_hdr(request, "Access-Control-Allow-Origin", origin);
    httpd_resp_set_hdr(request, "Vary", "Origin");
}

esp_err_t UploadOptionsHandler(httpd_req_t* request) {
    DeviceManagementHttpService::NotifyActivity();
    char origin[128] = {};
    if (httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) == ESP_OK) {
        AddPageCorsHeaders(request, origin);
    }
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
    if (httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) == ESP_OK) {
        AddPageCorsHeaders(request, origin);
    }
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_status(request, status_code);
    return httpd_resp_sendstr(request, body);
}

esp_err_t UploadPageHandler(httpd_req_t* request) {
    DeviceManagementHttpService::NotifyActivity();
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, kUploadPage, HTTPD_RESP_USE_STRLEN);
}

esp_err_t FirmwareUploadHandler(httpd_req_t* request) {
    DeviceManagementHttpService::NotifyActivity();
    char origin[128] = {};
    if (httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) == ESP_OK) {
        AddPageCorsHeaders(request, origin);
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
        DeviceManagementHttpService::NotifyActivity();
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

    // Release the upload buffer before allocating the metadata scan buffer.
    buffer.reset();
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

    XiaozhiBuildMetadata build_metadata{};
    const bool metadata_valid = ReadBuildMetadata(update_partition, image_size, build_metadata);
    char firmware_sha256[65] = {};
    FormatSha256(app_description.app_elf_sha256,
                 sizeof(app_description.app_elf_sha256), firmware_sha256);

    const time_t now = std::time(nullptr);
    const uint64_t upload_epoch = now > 1700000000
        ? static_cast<uint64_t>(now) : 0;
    SaveLastUploadEpoch(upload_epoch);
    const std::string upload_time = FormatUtc8Time(upload_epoch);

    if (metadata_valid) {
        ESP_LOGI(kTag, "Firmware upload validated: version=%s build=%s (UTC+8) git=%s sha256=%s size=%u partition=%s",
                 build_metadata.version, build_metadata.build_datetime,
                 build_metadata.git_commit, firmware_sha256,
                 static_cast<unsigned>(image_size), update_partition->label);
    } else {
        ESP_LOGW(kTag, "Firmware upload validated but project build metadata was not found; app descriptor date/time is not used as project build time");
    }

    char build_date[11] = {};
    char build_time[9] = {};
    if (metadata_valid) {
        std::memcpy(build_date, build_metadata.build_datetime, 10);
        std::memcpy(build_time, build_metadata.build_datetime + 11, 8);
    }
    char success_body[384] = {};
    std::snprintf(success_body, sizeof(success_body),
        "{\"status\":\"ok\",\"metadata_valid\":%s,\"version\":\"%s\","
        "\"build_date\":\"%s\",\"build_time\":\"%s\","
        "\"build_datetime\":\"%s\",\"git_commit\":\"%s\","
        "\"upload_time\":\"%s\",\"sha256\":\"%s\"}",
        metadata_valid ? "true" : "false",
        metadata_valid ? build_metadata.version :
            (IsSafeFirmwareVersion(app_description.version, sizeof(app_description.version))
                ? app_description.version : "unknown"),
        build_date, build_time,
        metadata_valid ? build_metadata.build_datetime : "",
        metadata_valid ? build_metadata.git_commit : "",
        upload_time.c_str(), firmware_sha256);
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_sendstr(request, success_body);

    // Restore the original OTA sequence that was used by the earlier working implementation.
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
    return ESP_OK;
}

}  // namespace

bool Start() {
    std::lock_guard<std::mutex> lock(g_server_mutex);
    if (g_server != nullptr) {
        return true;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8081;
    config.ctrl_port = 32769;  // The song-index server uses the default control port.
    config.max_uri_handlers = 4;
    config.max_open_sockets = 2;
    config.stack_size = 8192;
    config.recv_wait_timeout = 60;
    config.send_wait_timeout = 10;

    const esp_err_t start_error = httpd_start(&g_server, &config);
    if (start_error != ESP_OK) {
        ESP_LOGE(kTag, "Failed to start local firmware OTA server: %s",
                 esp_err_to_name(start_error));
        g_server = nullptr;
        return false;
    }

    httpd_uri_t page = {};
    page.uri = "/";
    page.method = HTTP_GET;
    page.handler = UploadPageHandler;

    httpd_uri_t firmware_info = {};
    firmware_info.uri = "/firmware";
    firmware_info.method = HTTP_GET;
    firmware_info.handler = FirmwareInfoHandler;

    httpd_uri_t upload = {};
    upload.uri = "/upload";
    upload.method = HTTP_POST;
    upload.handler = FirmwareUploadHandler;

    httpd_uri_t upload_options = {};
    upload_options.uri = "/upload";
    upload_options.method = HTTP_OPTIONS;
    upload_options.handler = UploadOptionsHandler;

    if (httpd_register_uri_handler(g_server, &page) != ESP_OK ||
        httpd_register_uri_handler(g_server, &firmware_info) != ESP_OK ||
        httpd_register_uri_handler(g_server, &upload) != ESP_OK ||
        httpd_register_uri_handler(g_server, &upload_options) != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register local firmware OTA routes");
        httpd_stop(g_server);
        g_server = nullptr;
        return false;
    }

    ESP_LOGI(kTag, "Local Wi-Fi firmware OTA page listening on HTTP port %u",
             static_cast<unsigned>(config.server_port));
    return true;
}

void Stop() {
    std::lock_guard<std::mutex> lock(g_server_mutex);
    if (g_server != nullptr) {
        httpd_handle_t server = g_server;
        g_server = nullptr;
        const esp_err_t error = httpd_stop(server);
        if (error != ESP_OK) {
            ESP_LOGW(kTag, "Failed to stop local firmware OTA server: %s", esp_err_to_name(error));
        } else {
            ESP_LOGI(kTag, "Local firmware OTA server stopped");
        }
    }
}

}  // namespace WifiOtaHttpServer
