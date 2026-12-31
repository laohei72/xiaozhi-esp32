#include "music_index_http_server.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <string>

#include <esp_http_server.h>
#include <esp_log.h>

#include "music_index_manager.h"
#include "device_management_http_service.h"

#include <mutex>

namespace MusicIndexHttpServer {
namespace {

constexpr char kTag[] = "MusicIndexHttp";
httpd_handle_t g_server = nullptr;
std::mutex g_server_mutex;
constexpr size_t kMaxUploadBytes = 128 * 1024;
constexpr size_t kReceiveChunkBytes = 1024;

const char kUploadPage[] = R"HTML(
<!doctype html><html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>小智设备管理</title>
<style>
body{font-family:system-ui,sans-serif;max-width:760px;margin:28px auto;padding:0 16px;line-height:1.6;color:#202124;background:#f7f8fa}
header{margin-bottom:20px}h1{font-size:25px;margin:0 0 6px}.subtitle{color:#5f6368;margin:0}
section{background:#fff;border:1px solid #dfe1e5;border-radius:14px;padding:20px;margin:16px 0}
h2{font-size:19px;margin:0 0 8px}p{margin:8px 0}input[type=file]{display:block;margin:14px 0;max-width:100%}
button{border:0;border-radius:8px;padding:11px 18px;background:#1769aa;color:#fff;font-size:15px;cursor:pointer}
button:disabled{opacity:.55;cursor:wait}.status{white-space:pre-wrap;margin-top:12px;min-height:24px}
progress{width:100%;height:16px;margin-top:10px}.note{font-size:13px;color:#666}
.warning{color:#8a4b00;background:#fff8e6;border-radius:8px;padding:10px}
.info{margin-top:12px;padding:14px;background:#f8fafc;border:1px solid #dfe1e5;border-radius:10px;font-size:14px;overflow-wrap:anywhere}.info b{display:block;margin-bottom:6px}.info .hash{font-family:ui-monospace,monospace;word-break:break-all}
</style></head><body>
<header><h1>小智设备管理</h1><p class="subtitle">TF卡歌曲索引导入与 Wi-Fi 固件升级，统一在此页面操作。</p></header>
<section><h2>一、TF卡歌曲索引导入</h2>
<p>选择电脑生成的 <code>song_index.json</code>，上传到小智。只有完整校验通过后才会替换旧索引。</p>
<input id="indexFile" type="file" accept=".json,application/json"><button id="indexUpload">上传歌曲索引</button>
<div id="indexStatus" class="status">等待选择文件。</div></section>
<section><h2>二、Wi-Fi 固件升级</h2>
<p>选择本项目构建生成的 <code>xiaozhi.bin</code>。设备只写入非运行中的 OTA 应用分区，不擦除提醒、歌曲索引、NVS 或 assets 数据。</p>
<p class="warning">升级期间请保持设备供电和 Wi-Fi 连接，不要关闭页面或重启设备。仅在可信的家庭局域网内使用，不要把升级端口映射到公网。</p>
<div id="runningFirmwareInfo" class="info" aria-live="polite">正在读取当前运行固件信息……</div>
<input id="firmwareFile" type="file" accept=".bin,application/octet-stream"><button id="firmwareUpload">确认上传并升级</button>
<progress id="firmwareProgress" max="100" value="0"></progress><div id="firmwareStatus" class="status">等待选择 xiaozhi.bin。</div></section>
<script>
const indexInput=document.getElementById('indexFile'),indexButton=document.getElementById('indexUpload'),indexStatus=document.getElementById('indexStatus');
indexButton.addEventListener('click',async()=>{
 const file=indexInput.files&&indexInput.files[0];if(!file){indexStatus.textContent='请先选择song_index.json';return;}
 if(file.size===0||file.size>131072){indexStatus.textContent='文件为空或超过128 KB';return;}
 indexButton.disabled=true;indexStatus.textContent='正在上传 '+file.name+'（'+file.size+' 字节）...';
 try{const response=await fetch('/music-index/upload',{method:'POST',headers:{'Content-Type':'application/json'},body:file});const data=await response.json();
 if(!response.ok||data.status!=='ok')indexStatus.textContent='导入失败：'+(data.error||response.statusText);
 else indexStatus.textContent='导入成功！\n歌曲数量：'+data.song_count+' 首\n索引已保存到ESP32。';
 }catch(error){indexStatus.textContent='上传中断：'+error;}finally{indexButton.disabled=false;}
});
const firmwareInput=document.getElementById('firmwareFile'),firmwareButton=document.getElementById('firmwareUpload'),firmwareStatus=document.getElementById('firmwareStatus'),firmwareProgress=document.getElementById('firmwareProgress'),runningFirmwareInfo=document.getElementById('runningFirmwareInfo');
function showRunningFirmwareInfo(info){
 runningFirmwareInfo.replaceChildren();
 const heading=document.createElement('b');heading.textContent='当前运行固件信息';runningFirmwareInfo.appendChild(heading);
 const fields=[['软件版本',info.version],['编译日期和时间',info.build_datetime?info.build_datetime+' (UTC+8)':''],['Git Commit',info.git_commit],['最近上传时间',info.last_upload_time]];
 fields.forEach(([label,value])=>{const line=document.createElement('div');line.textContent=label+'：'+(value||'未知');runningFirmwareInfo.appendChild(line);});
 const hash=document.createElement('div');hash.className='hash';hash.textContent='App SHA256：'+(info.app_sha256||'未知');runningFirmwareInfo.appendChild(hash);
}
fetch('http://'+location.hostname+':8081/firmware',{cache:'no-store'}).then(response=>{if(!response.ok)throw new Error('HTTP '+response.status);return response.json();}).then(info=>{if(info.status!=='ok')throw new Error('设备返回数据异常');showRunningFirmwareInfo(info);}).catch(error=>{runningFirmwareInfo.textContent='当前固件信息读取失败：'+error.message+'。请确认设备 OTA 服务（8081端口）已启动后刷新页面。';});
firmwareButton.addEventListener('click',()=>{
 const file=firmwareInput.files&&firmwareInput.files[0];if(!file){firmwareStatus.textContent='请先选择 xiaozhi.bin';return;}
 if(!file.name.toLowerCase().endsWith('.bin')||file.size<512){firmwareStatus.textContent='请选择有效的 .bin 固件文件';return;}
 if(!confirm('即将升级设备固件。请确认文件是为本项目 ESP32-S3 小智板构建的 xiaozhi.bin。继续吗？'))return;
 firmwareButton.disabled=true;firmwareInput.disabled=true;firmwareProgress.value=0;firmwareStatus.textContent='正在连接 OTA 服务...';
 const xhr=new XMLHttpRequest();xhr.open('POST','http://'+location.hostname+':8081/upload');xhr.setRequestHeader('Content-Type','application/octet-stream');
 xhr.upload.onprogress=e=>{if(e.lengthComputable){firmwareProgress.value=Math.round(e.loaded/e.total*100);firmwareStatus.textContent='正在上传固件：'+firmwareProgress.value+'%';}};
 xhr.onload=()=>{let data={};try{data=JSON.parse(xhr.responseText);}catch(e){}
 if(xhr.status===200&&data.status==='ok'){firmwareProgress.value=100;firmwareStatus.textContent='固件上传并校验成功，已设置为下次启动分区。\n固件版本：'+(data.version||'未知')+'\n编译日期：'+(data.build_date||'未知')+'\n编译时间：'+(data.build_time||'未知')+'\n固件 SHA256：'+(data.sha256||'未知')+'\n\n设备即将自动重启。重启后请查看串口启动日志中的 Firmware 信息，确认实际运行版本。';}
 else{firmwareStatus.textContent='升级失败：'+(data.error||('HTTP '+xhr.status));firmwareButton.disabled=false;firmwareInput.disabled=false;}};
 xhr.onerror=()=>{firmwareStatus.textContent='与设备的连接已断开。固件可能已经写入成功，设备正在重启；也可能是连接异常导致结果暂时无法确认。\n请等待约1分钟，待设备重新上线后刷新本页面并检查固件版本。不要立即重复上传。';};
 xhr.send(file);
});
</script></body></html>
)HTML";

esp_err_t SendJson(httpd_req_t* request, int status_code, const char* status,
                   const char* message, size_t song_count = 0) {
    char body[384] = {};
    if (status_code == 200) {
        std::snprintf(body, sizeof(body),
                      "{\"status\":\"%s\",\"song_count\":%u}",
                      status, static_cast<unsigned>(song_count));
    } else {
        std::snprintf(body, sizeof(body),
                      "{\"status\":\"%s\",\"error\":\"%s\"}",
                      status, message != nullptr ? message : "unknown error");
    }
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (status_code != 200) httpd_resp_set_status(request, status_code == 413 ? "413 Payload Too Large" : "400 Bad Request");
    return httpd_resp_send(request, body, HTTPD_RESP_USE_STRLEN);
}

esp_err_t IndexPageHandler(httpd_req_t* request) {
    DeviceManagementHttpService::NotifyActivity();
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, kUploadPage, HTTPD_RESP_USE_STRLEN);
}

esp_err_t UploadHandler(httpd_req_t* request) {
    DeviceManagementHttpService::NotifyActivity();
    if (request->content_len == 0 || request->content_len > kMaxUploadBytes) {
        return SendJson(request, request->content_len > kMaxUploadBytes ? 413 : 400,
                        "error", "文件为空或超过128 KB限制");
    }

    if (!MusicIndexManager::BeginUpload()) {
        return SendJson(request, 400, "error", "LittleFS不可用，无法开始上传");
    }

    char buffer[kReceiveChunkBytes];
    size_t remaining = request->content_len;
    while (remaining > 0) {
        const size_t wanted = std::min(remaining, sizeof(buffer));
        const int received = httpd_req_recv(request, buffer, wanted);
        if (received <= 0) {
            MusicIndexManager::AbortUpload();
            ESP_LOGW(kTag, "Song index upload interrupted while receiving request body");
            return SendJson(request, 400, "error", "上传中断，旧索引未改变");
        }
        if (!MusicIndexManager::AppendUploadChunk(buffer, static_cast<size_t>(received))) {
            MusicIndexManager::AbortUpload();
            ESP_LOGE(kTag, "Failed writing a song index upload chunk");
            return SendJson(request, 400, "error", "写入临时文件失败，旧索引未改变");
        }
        remaining -= static_cast<size_t>(received);
    }

    std::string error;
    size_t imported_count = 0;
    if (!MusicIndexManager::FinishUpload(imported_count, error)) {
        ESP_LOGW(kTag, "Song index import rejected: %s", error.c_str());
        // Keep the response bounded and avoid copying untrusted JSON into an HTTP response.
        char message[192] = {};
        std::snprintf(message, sizeof(message), "%s", error.c_str());
        return SendJson(request, 400, "error", message);
    }

    ESP_LOGI(kTag, "Song index upload completed: %u songs",
             static_cast<unsigned>(imported_count));
    return SendJson(request, 200, "ok", nullptr, imported_count);
}

}  // namespace

bool Start() {
    std::lock_guard<std::mutex> lock(g_server_mutex);
    if (g_server != nullptr) return true;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8080;
    config.max_uri_handlers = 2;
    config.stack_size = 6144;
    config.recv_wait_timeout = 20;
    config.send_wait_timeout = 10;

    const esp_err_t start_error = httpd_start(&g_server, &config);
    if (start_error != ESP_OK) {
        ESP_LOGE(kTag, "Failed to start local song index HTTP server: %s",
                 esp_err_to_name(start_error));
        g_server = nullptr;
        return false;
    }

    httpd_uri_t page = {};
    page.uri = "/music-index";
    page.method = HTTP_GET;
    page.handler = IndexPageHandler;
    page.user_ctx = nullptr;

    httpd_uri_t upload = {};
    upload.uri = "/music-index/upload";
    upload.method = HTTP_POST;
    upload.handler = UploadHandler;
    upload.user_ctx = nullptr;

    if (httpd_register_uri_handler(g_server, &page) != ESP_OK ||
        httpd_register_uri_handler(g_server, &upload) != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register local song index HTTP routes");
        httpd_stop(g_server);
        g_server = nullptr;
        return false;
    }

    ESP_LOGI(kTag, "Song index import page listening on HTTP port %u",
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
            ESP_LOGW(kTag, "Failed to stop song index HTTP server: %s", esp_err_to_name(error));
        } else {
            ESP_LOGI(kTag, "Song index HTTP server stopped");
        }
    }
}

}  // namespace MusicIndexHttpServer
