#include "dfplayer_controller.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_log_buffer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "settings.h"
#define TAG "DFPlayer"
namespace {
constexpr uart_port_t kUart=UART_NUM_2;
constexpr gpio_num_t kTx=GPIO_NUM_17, kRx=GPIO_NUM_21, kBusy=GPIO_NUM_38;
constexpr uint32_t kLockMs=250, kResponseMs=1000;
constexpr uint8_t kStart=0x7E,kVersion=0xFF,kLength=0x06,kEnd=0xEF;
}
DFPlayerController& DFPlayerController::GetInstance(){static DFPlayerController v;return v;}
bool DFPlayerController::Initialize(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return false;
 if(initialized_)return true;
 // DFPlayer owns UART2. Remove any stale driver instance instead of
 // silently reusing another module's RX ring buffer or ISR state.
 if(uart_is_driver_installed(kUart)){
  esp_err_t delete_err=uart_driver_delete(kUart);
  if(delete_err!=ESP_OK){
   last_status_="failed";
   ESP_LOGE(TAG,"uart driver delete failed: %s",esp_err_to_name(delete_err));
   return false;
  }
  ESP_LOGW(TAG,"Removed pre-existing UART2 driver before DFPlayer initialization");
 }
 uart_config_t c={}; c.baud_rate=9600;c.data_bits=UART_DATA_8_BITS;c.parity=UART_PARITY_DISABLE;
 c.stop_bits=UART_STOP_BITS_1;c.flow_ctrl=UART_HW_FLOWCTRL_DISABLE;c.source_clk=UART_SCLK_DEFAULT;
 esp_err_t e=uart_param_config(kUart,&c);
 if(e!=ESP_OK){last_status_="failed";ESP_LOGE(TAG,"uart config: %s",esp_err_to_name(e));return false;}
 e=uart_set_pin(kUart,kTx,kRx,UART_PIN_NO_CHANGE,UART_PIN_NO_CHANGE);
 if(e!=ESP_OK){last_status_="failed";ESP_LOGE(TAG,"uart set pin: %s",esp_err_to_name(e));return false;}
 e=uart_driver_install(kUart,1024,0,0,nullptr,0);
 if(e!=ESP_OK){last_status_="failed";ESP_LOGE(TAG,"uart driver install: %s",esp_err_to_name(e));return false;}
 if(uart_flush_input(kUart)!=ESP_OK)ESP_LOGW(TAG,"Initial UART RX buffer flush failed");
 gpio_config_t g={};g.pin_bit_mask=1ULL<<kBusy;g.mode=GPIO_MODE_INPUT;
 g.pull_up_en=GPIO_PULLUP_ENABLE;g.pull_down_en=GPIO_PULLDOWN_DISABLE;g.intr_type=GPIO_INTR_DISABLE;
 if(gpio_config(&g)!=ESP_OK){last_status_="failed";ESP_LOGE(TAG,"BUSY GPIO configuration failed");return false;}
 busy_pin_configured_=true;
 Settings s("dfplayer", false);
 volume_=static_cast<int>(std::clamp<int32_t>(s.GetInt("volume",15),0,30));

 // UART readiness is separate from successful communication with the module.
 initialized_=true;
 last_command_="initialize";
 last_status_="communication_unverified";
 last_confirmed_=false;
 ESP_LOGI(TAG,"step 1 UART2 ready: 9600 8N1, TX=%d RX=%d BUSY=%d",(int)kTx,(int)kRx,(int)kBusy);
 ESP_LOGI(TAG,"step 2 waiting 2000 ms for DFPlayer startup");
 vTaskDelay(pdMS_TO_TICKS(2000));

 auto reset_and_wait=[&](int round){
  ESP_LOGI(TAG,"round %d: sending reset 0x0C, feedback=0",round);
  if(!SendCommandLocked(0x0C,0,false)){ESP_LOGE(TAG,"round %d: reset TX failed",round);return false;}
  ESP_LOGI(TAG,"round %d: reset sent; waiting 1500 ms for restart",round);
  std::array<uint8_t,64> raw{};size_t used=0;
  TickType_t start=xTaskGetTickCount(),limit=pdMS_TO_TICKS(1500);
  while(xTaskGetTickCount()-start<limit){
   uint8_t byte=0;
   if(uart_read_bytes(kUart,&byte,1,pdMS_TO_TICKS(20))==1&&used<raw.size())raw[used++]=byte;
  }
  if(used){ESP_LOGI(TAG,"round %d: %u unsolicited UART byte(s) during reset wait:",round,(unsigned)used);ESP_LOG_BUFFER_HEX(TAG,raw.data(),used);}
  else ESP_LOGI(TAG,"round %d: no unsolicited UART bytes during reset wait",round);
  ESP_LOGI(TAG,"round %d: BUSY level after reset=%d",round,busy_pin_configured_?gpio_get_level(kBusy):-1);
  return true;
 };
 auto configure_tf=[&](int round){
  ESP_LOGI(TAG,"round %d: selecting TF 0x09 param=0x0002 feedback=0",round);
  if(!SendCommandLocked(0x09,0x0002,false)){ESP_LOGE(TAG,"round %d: select TF TX failed",round);return false;}
  vTaskDelay(pdMS_TO_TICKS(200));
  ESP_LOGI(TAG,"round %d: setting volume 0x06 param=%d feedback=0",round,volume_);
  if(!SendCommandLocked(0x06,static_cast<uint16_t>(volume_),false)){ESP_LOGE(TAG,"round %d: set volume TX failed",round);return false;}
  vTaskDelay(pdMS_TO_TICKS(200));
  return true;
 };

 bool verified=false;uint16_t file_count=0;
 for(int round=1;round<=2&&!verified;++round){
  if(round==1)ESP_LOGI(TAG,"step 3 first reset/wake experiment");
  else ESP_LOGW(TAG,"step 7 first query failed; performing the only retry");
  if(!reset_and_wait(round)||!configure_tf(round))continue;
  ESP_LOGI(TAG,"round %d: querying TF file count 0x48 feedback=0 timeout=1000 ms",round);
  if(QueryLocked(0x48,file_count)){
   verified=true;last_device_count_=file_count;tf_card_present_=file_count>0;
   last_status_="confirmed";last_confirmed_=true;
   ESP_LOGI(TAG,"round %d: query 0x48 VALID response, file_count=%u, TF=%s",
            round,file_count,tf_card_present_?"present":"empty_or_absent");
  }else{
   ESP_LOGW(TAG,"round %d: query 0x48 timeout/invalid response; BUSY=%d",
            round,busy_pin_configured_?gpio_get_level(kBusy):-1);
  }
 }
 if(!verified){last_status_="timeout";last_confirmed_=false;
  ESP_LOGE(TAG,"UART is ready, but DFPlayer communication was NOT verified after two rounds");
 }else ESP_LOGI(TAG,"DFPlayer communication verified by valid 0x48 response; file_count=%u",file_count);
 ESP_LOGI(TAG,"initialization finished: uart_ready=true module_verified=%s volume=%d",verified?"true":"false",volume_);
 return true;
}
bool DFPlayerController::ReadyLocked()const{return initialized_;}
bool DFPlayerController::SendCommandLocked(uint8_t cmd,uint16_t p,bool feedback){
 if(!initialized_)return false;
 uint8_t hi=p>>8,lo=p&255,fb=feedback?1:0;
 uint16_t sum=static_cast<uint16_t>(0U-(kVersion+kLength+cmd+fb+hi+lo));
 std::array<uint8_t,10> f={kStart,kVersion,kLength,cmd,fb,hi,lo,
  static_cast<uint8_t>(sum>>8),static_cast<uint8_t>(sum&255),kEnd};
 int n=uart_write_bytes(kUart,f.data(),f.size());
 if(n!=static_cast<int>(f.size())){last_status_="failed";last_confirmed_=false;return false;}
 ESP_LOGI(TAG,"TX command=0x%02X feedback=%u param=0x%04X, frame:",cmd,fb,p);
 ESP_LOG_BUFFER_HEX(TAG,f.data(),f.size());
 esp_err_t tx_wait=uart_wait_tx_done(kUart,pdMS_TO_TICKS(100));
 if(tx_wait!=ESP_OK){ESP_LOGW(TAG,"uart_wait_tx_done: %s",esp_err_to_name(tx_wait));}
 last_status_="sent";last_confirmed_=false;return true;
}
bool DFPlayerController::ReadFrameLocked(uint8_t cmd,const std::array<uint8_t,10>& transmitted_frame,uint16_t& value,uint32_t timeout){
 // DFPlayer replies use a fixed 10-byte frame. Read byte-by-byte so fragmented
 // UART deliveries are assembled independently of driver packet boundaries.
 constexpr size_t kFrameSize=10;
 constexpr uint32_t kInterByteTimeoutMs=50;
 std::array<uint8_t,kFrameSize> frame{};
 std::array<uint8_t,1024> raw{};
 size_t used=0,raw_used=0;
 TickType_t start=xTaskGetTickCount(),last_byte=0,limit=pdMS_TO_TICKS(timeout);
 const TickType_t inter_byte_limit=pdMS_TO_TICKS(kInterByteTimeoutMs);
 while(xTaskGetTickCount()-start<limit){
  uint8_t byte=0;
  if(uart_read_bytes(kUart,&byte,1,pdMS_TO_TICKS(20))!=1)continue;
  const TickType_t now=xTaskGetTickCount();
  if(raw_used<raw.size())raw[raw_used++]=byte;

  // Discard an incomplete frame after an inter-byte gap, then reconsider
  // the current byte as a possible new frame header.
  if(used>0&&now-last_byte>inter_byte_limit)used=0;
  last_byte=now;

  if(used==0){
   if(byte==kStart)frame[used++]=byte;
   continue;
  }

  frame[used++]=byte;
  if(used==2&&frame[1]!=kVersion){
   used=(byte==kStart)?1:0;
   if(used==1)frame[0]=byte;
   continue;
  }
  if(used==3&&frame[2]!=kLength){
   used=(byte==kStart)?1:0;
   if(used==1)frame[0]=byte;
   continue;
  }
  if(used!=kFrameSize)continue;

  const uint16_t expected_sum=static_cast<uint16_t>(
      0U-(frame[1]+frame[2]+frame[3]+frame[4]+frame[5]+frame[6]));
  const bool valid=frame[0]==kStart&&frame[1]==kVersion&&
      frame[2]==kLength&&frame[3]==cmd&&frame[9]==kEnd&&
      frame[7]==static_cast<uint8_t>(expected_sum>>8)&&
      frame[8]==static_cast<uint8_t>(expected_sum&0xFF);
  if(valid){
   // Some UART paths expose the transmitted bytes on RX. An exact byte-for-byte
   // copy of this query is a TX echo, not proof that the DFPlayer answered.
   if(std::equal(frame.begin(),frame.end(),transmitted_frame.begin())){
    ESP_LOGW(TAG,"WARNING! TX echo received, check wiring or uart_set_pin! (query=0x%02X); discarding echo and waiting for module response",cmd);
    used=0;
    continue;
   }
   value=static_cast<uint16_t>((static_cast<uint16_t>(frame[5])<<8)|frame[6]);
   ESP_LOGI(TAG,"RX query 0x%02X valid 10-byte response value=%u; raw bytes=%u",
            cmd,value,(unsigned)raw_used);
   if(raw_used)ESP_LOG_BUFFER_HEX(TAG,raw.data(),raw_used);
   return true;
  }

  ESP_LOGW(TAG,"RX query 0x%02X discarded invalid 10-byte frame:",cmd);
  ESP_LOG_BUFFER_HEX(TAG,frame.data(),frame.size());
  used=0;
 }
 ESP_LOGW(TAG,"RX query 0x%02X timeout after %u ms; received %u byte(s)",
          cmd,(unsigned)timeout,(unsigned)raw_used);
 if(raw_used)ESP_LOG_BUFFER_HEX(TAG,raw.data(),raw_used);
 else ESP_LOGW(TAG,"RX query 0x%02X: no UART bytes received",cmd);
 return false;
}
bool DFPlayerController::QueryLocked(uint8_t cmd,uint16_t& value){
 constexpr uint8_t feedback=0;
 constexpr uint16_t parameter=0;
 const uint16_t sum=static_cast<uint16_t>(0U-(kVersion+kLength+cmd+feedback+
     static_cast<uint8_t>(parameter>>8)+static_cast<uint8_t>(parameter&0xFF)));
 const std::array<uint8_t,10> transmitted_frame={
     kStart,kVersion,kLength,cmd,feedback,0,0,
     static_cast<uint8_t>(sum>>8),static_cast<uint8_t>(sum&0xFF),kEnd};
 uart_flush_input(kUart);
 ESP_LOGI(TAG,"TX query 0x%02X feedback=0, timeout=%u ms",cmd,(unsigned)kResponseMs);
 if(!SendCommandLocked(cmd,parameter,false)){ESP_LOGE(TAG,"TX query 0x%02X failed",cmd);return false;}
 return ReadFrameLocked(cmd,transmitted_frame,value,kResponseMs);
}
int DFPlayerController::CheckCardLocked(){
 // 0x3F is an unsolicited power-on device bitmask, not a query command.
 // 0x48 is the MP3-TF-16P TF-card file-count query.
 uint16_t file_count=0;
 if(!QueryLocked(0x48,file_count)){last_status_="timeout";return -1;}
 last_device_count_=file_count;
 tf_card_present_=file_count>0;
 return tf_card_present_?1:0;
}
std::string DFPlayerController::ResultLocked(const char* s, bool confirmed, const char* msg, const char* code) const {
 char b[512];
 if (code) {
  std::snprintf(b, sizeof(b),
                "{\"status\":\"%s\",\"confirmed\":%s,\"message\":\"%s\",\"code\":\"%s\",\"last_command\":\"%s\"}",
                s, confirmed ? "true" : "false", msg, code, last_command_.c_str());
 } else {
  std::snprintf(b, sizeof(b),
                "{\"status\":\"%s\",\"confirmed\":%s,\"message\":\"%s\",\"last_command\":\"%s\"}",
                s, confirmed ? "true" : "false", msg, last_command_.c_str());
 }
 return b;
}
std::string DFPlayerController::Play(uint16_t t){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\",\"message\":\"本地播放器正忙\"}";
 last_command_="play";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(t<1||t>3000)return ResultLocked("rejected",false,"曲目编号必须为1到3000","local_player_command_rejected");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 if(!SendCommandLocked(0x03,t))return ResultLocked("failed",false,"播放命令发送失败","local_player_command_failed");
 return ResultLocked("sent",false,"播放命令已发送，尚未收到播放器确认");
}
std::string DFPlayerController::TogglePlayPause(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 const bool playing=busy_pin_configured_&&gpio_get_level(kBusy)==0;
 last_command_=playing?"pause":"resume";
 if(!SendCommandLocked(playing?0x0E:0x0D,0))return ResultLocked("failed",false,"播放/暂停命令发送失败","local_player_command_failed");
 return ResultLocked("sent",false,playing?"暂停命令已发送，尚未收到播放器确认":"继续命令已发送，尚未收到播放器确认");
}
#define DFPLAYER_SIMPLE_METHOD(Method,Name,Cmd,Message) \
std::string DFPlayerController::Method(){std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);\
if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";\
last_command_=Name;if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");\
if(Cmd != 0x16){int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");}\
if(!SendCommandLocked(Cmd,0))return ResultLocked("failed",false,Message,"local_player_command_failed");\
return ResultLocked("sent",false,Message "命令已发送，尚未收到播放器确认");}
DFPLAYER_SIMPLE_METHOD(Pause,"pause",0x0E,"暂停")
DFPLAYER_SIMPLE_METHOD(Resume,"resume",0x0D,"继续")
DFPLAYER_SIMPLE_METHOD(Stop,"stop",0x16,"停止")
DFPLAYER_SIMPLE_METHOD(Next,"next",0x01,"下一首")
DFPLAYER_SIMPLE_METHOD(Previous,"previous",0x02,"上一首")
#undef DFPLAYER_SIMPLE_METHOD
std::string DFPlayerController::SetVolume(int v){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="volume";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 if(v<0||v>30)return ResultLocked("rejected",false,"音量范围必须为0到30","local_player_command_rejected");
 if(!SendCommandLocked(0x06,v))return ResultLocked("failed",false,"音量命令发送失败","local_player_command_failed");
 volume_=v;Settings s("dfplayer",true);s.SetInt("volume",v);return ResultLocked("sent",false,"音量命令已发送，尚未收到播放器确认");
}
std::string DFPlayerController::Status(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="status";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 // Use the verified MP3-TF-16P 0x48 TF file-count query as the communication
 // check. Do not gate this status call on the problematic 0x42 response.
 uint16_t file_count=0;
 if(!QueryLocked(0x48,file_count)){last_status_="timeout";last_confirmed_=false;return ResultLocked("timeout",false,"查询TF卡歌曲数量超时","local_player_command_timeout");}
 last_player_state_=-1;last_device_count_=file_count;tf_card_present_=file_count>0;
 int busy=busy_pin_configured_?gpio_get_level(kBusy):1;
 char b[512];std::snprintf(b,sizeof(b),"{\"status\":\"confirmed\",\"confirmed\":true,\"initialized\":true,\"tf_card_present\":%s,\"tf_file_count\":%u,\"busy\":%s,\"player_state\":%d,\"volume\":%d,\"last_command\":\"status\"}",tf_card_present_?"true":"false",file_count,busy==0?"true":"false",last_player_state_,volume_);
 last_status_="confirmed";last_confirmed_=true;if(!tf_card_present_)return "{\"status\":\"error\",\"confirmed\":true,\"initialized\":true,\"tf_card_present\":false,\"code\":\"local_player_no_tf_card\",\"message\":\"DFPlayer未检测到TF卡\"}";return b;
}
