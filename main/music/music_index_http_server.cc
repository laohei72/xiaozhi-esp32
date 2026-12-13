#include "music_index_http_server.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <string>

#include <esp_http_server.h>
#include <esp_log.h>

#include "music_index_manager.h"

namespace MusicIndexHttpServer {
namespace {

constexpr char kTag[] = "MusicIndexHttp";
constexpr size_t kMaxUploadBytes = 128 * 1024;
constexpr size_t kReceiveChunkBytes = 1024;

const char kUploadPage[] = R"HTML(
<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>TF卡歌曲索引导入</title>
<style>
body{font-family:system-ui,sans-serif;max-width:620px;margin:40px auto;padding:0 18px;line-height:1.6}
main{border:1px solid #ddd;border-radius:12px;padding:22px}
button{padding:10px 18px;margin-top:16px;cursor:pointer}
#status{white-space:pre-wrap;margin-top:16px}
</style>
</head>
<body>
<main>
<h2>TF卡歌曲索引导入</h2>
<p>选择电脑生成的 <code>song_index.json</code>，上传到小智。上传过程中会分块写入临时文件；只有完整校验通过后才替换旧索引。</p>
<input id="file" type="file" accept=".json,application/json">
<br>
<button id="upload">上传歌曲索引</button>
<div id="status">等待选择文件。</div>
</main>
<script>
const input=document.getElementById('file');
const button=document.getElementById('upload');
const status=document.getElementById('status');
button.addEventListener('click',async()=>{
  const file=input.files&&input.files[0];
  if(!file){status.textContent='请先选择song_index.json';return;}
  if(file.size===0||file.size>131072){status.textContent='文件为空或超过128 KB';return;}
  button.disabled=true;
  status.textContent='正在上传 '+file.name+'（'+file.size+' 字节）...';
  try{
    const response=await fetch('/music-index/upload',{
      method:'POST',
      headers:{'Content-Type':'application/json'},
      body:file
    });
    const data=await response.json();
    if(!response.ok||data.status!=='ok'){
      status.textContent='导入失败：'+(data.error||response.statusText);
    }else{
      status.textContent='导入成功！\\n歌曲数量：'+data.song_count+' 首\\n索引已保存到ESP32。';
    }
  }catch(error){
    status.textContent='上传中断：'+error;
  }finally{
    button.disabled=false;
  }
});
</script>
</body>
</html>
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
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, kUploadPage, HTTPD_RESP_USE_STRLEN);
}

esp_err_t UploadHandler(httpd_req_t* request) {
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
    static httpd_handle_t server = nullptr;
    if (server != nullptr) return true;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8080;
    config.max_uri_handlers = 2;
    config.stack_size = 6144;
    config.recv_wait_timeout = 20;
    config.send_wait_timeout = 10;

    const esp_err_t start_error = httpd_start(&server, &config);
    if (start_error != ESP_OK) {
        ESP_LOGE(kTag, "Failed to start local song index HTTP server: %s",
                 esp_err_to_name(start_error));
        server = nullptr;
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

    if (httpd_register_uri_handler(server, &page) != ESP_OK ||
        httpd_register_uri_handler(server, &upload) != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register local song index HTTP routes");
        httpd_stop(server);
        server = nullptr;
        return false;
    }

    ESP_LOGI(kTag, "Song index import page listening on HTTP port %u",
             static_cast<unsigned>(config.server_port));
    return true;
}

}  // namespace MusicIndexHttpServer
