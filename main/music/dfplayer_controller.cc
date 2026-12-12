#include "dfplayer_controller.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <esp_err.h>
#include <esp_timer.h>
#include <esp_log.h>
#include <esp_log_buffer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "settings.h"
#define TAG "DFPlayer"
namespace {
constexpr uart_port_t kUart=UART_NUM_2;
constexpr gpio_num_t kTx=GPIO_NUM_17, kRx=GPIO_NUM_14, kBusy=GPIO_NUM_38;
constexpr uint32_t kLockMs=250, kResponseMs=1000;
constexpr UBaseType_t kEventQueueDepth=16, kResponseQueueDepth=24;
constexpr uint8_t kStart=0x7E,kVersion=0xFF,kLength=0x06,kEnd=0xEF;
const char* BusyStateName(int level) {
 if (level < 0) return "unknown";
 // DFPlayer BUSY is conventionally active-low; this is diagnostic only,
 // and is deliberately not used to decide when a track has ended.
 return level == 0 ? "active (active-low)" : "inactive (active-low)";
}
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
 e=uart_driver_install(kUart,2048,0,0,nullptr,0);
 if(e!=ESP_OK){last_status_="failed";ESP_LOGE(TAG,"uart driver install: %s",esp_err_to_name(e));return false;}
 if(uart_flush_input(kUart)!=ESP_OK)ESP_LOGW(TAG,"Initial UART RX buffer flush failed");
 gpio_config_t g={};g.pin_bit_mask=1ULL<<kBusy;g.mode=GPIO_MODE_INPUT;
 g.pull_up_en=GPIO_PULLUP_ENABLE;g.pull_down_en=GPIO_PULLDOWN_DISABLE;g.intr_type=GPIO_INTR_DISABLE;
 if(gpio_config(&g)!=ESP_OK){last_status_="failed";ESP_LOGE(TAG,"BUSY GPIO configuration failed");return false;}
 busy_pin_configured_=true;

 // Start the sole UART reader only after all hardware setup succeeds, but
 // before the startup delay, reset command, or any query can be issued.
 playback_event_queue_=xQueueCreate(kEventQueueDepth,sizeof(uint16_t));
 uart_response_queue_=xQueueCreate(kResponseQueueDepth,sizeof(UartResponse));
 if(playback_event_queue_==nullptr||uart_response_queue_==nullptr){
  if(playback_event_queue_!=nullptr){vQueueDelete(playback_event_queue_);playback_event_queue_=nullptr;}
  if(uart_response_queue_!=nullptr){vQueueDelete(uart_response_queue_);uart_response_queue_=nullptr;}
  ESP_LOGE(TAG,"failed to create UART event/response queues");last_status_="failed";return false;
 }
 const BaseType_t rx_task_result=xTaskCreate(&DFPlayerController::UartRxTask,"dfp_uart_rx",3072,this,configMAX_PRIORITIES-2,&uart_rx_task_);
 if(rx_task_result!=pdPASS){
  uart_rx_task_=nullptr;vQueueDelete(playback_event_queue_);vQueueDelete(uart_response_queue_);
  playback_event_queue_=nullptr;uart_response_queue_=nullptr;
  ESP_LOGE(TAG,"failed to create the sole UART RX task");last_status_="failed";return false;
 }
 ESP_LOGI(TAG,"single UART RX task started before reset/query; event queue=%u response queue=%u",(unsigned)kEventQueueDepth,(unsigned)kResponseQueueDepth);
 Settings s("dfplayer", false);
 volume_=static_cast<int>(std::clamp<int32_t>(s.GetInt("volume",15),0,30));

 // UART readiness is separate from successful communication with the module.
 initialized_=true;
 last_command_="initialize";
 playback_state_=-1; current_track_=0;
 last_status_="communication_unverified";
 last_confirmed_=false;
 ESP_LOGI(TAG,"step 1 UART2 ready: 9600 8N1, TX=%d RX=%d BUSY=%d",(int)kTx,(int)kRx,(int)kBusy);
 ESP_LOGI(TAG,"step 2 waiting 2000 ms for DFPlayer startup");
 vTaskDelay(pdMS_TO_TICKS(2000));

 auto reset_and_wait=[&](int round){
  ESP_LOGI(TAG,"round %d: sending reset 0x0C, feedback=0",round);
  if(!SendCommandLocked(0x0C,0,false)){ESP_LOGE(TAG,"round %d: reset TX failed",round);return false;}
  ESP_LOGI(TAG,"round %d: reset sent; waiting 1500 ms for restart",round);
  vTaskDelay(pdMS_TO_TICKS(1500));
  ESP_LOGI(TAG,"round %d: reset wait complete; RX totals valid=%u invalid=%u events=%u event_drops=%u response_drops=%u",round,(unsigned)rx_valid_frames_.load(),(unsigned)rx_invalid_frames_.load(),(unsigned)rx_event_frames_.load(),(unsigned)rx_event_queue_drops_.load(),(unsigned)rx_response_queue_drops_.load());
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
 if (playback_monitor_task_ == nullptr) {
  const BaseType_t task_result = xTaskCreate(&DFPlayerController::PlaybackMonitorTask, "dfp_play_mon", 3072, this, 4, &playback_monitor_task_);
  if (task_result != pdPASS) { playback_monitor_task_ = nullptr; ESP_LOGE(TAG, "failed to create DFPlayer playback monitor task"); }
  else ESP_LOGI(TAG, "DFPlayer playback monitor task started (1 s 0x42 status polling; GPIO38 BUSY is diagnostic only)");
 }
 return true;
}
bool DFPlayerController::ReadyLocked()const{return initialized_;}
void DFPlayerController::StartPlaybackTrackingLocked(uint8_t repeat_count) {
 if(playback_event_queue_!=nullptr){
  uint16_t stale_track=0;unsigned stale_events=0;
  while(xQueueReceive(playback_event_queue_,&stale_track,0)==pdTRUE)++stale_events;
  if(stale_events)ESP_LOGW(TAG,"discarded %u stale 0x3D event(s) before starting new playback",stale_events);
 }
 repeat_count_ = std::clamp<uint8_t>(repeat_count, 1, 99);
 completed_play_count_ = 0;
 playback_elapsed_ms_ = 0;
 playback_segment_start_ms_ = 0;
 playback_segment_active_ = false;
 playback_seen_playing_ = false;
 folder_sequence_active_ = false;
 folder_sequence_track_count_ = 0;
 folder_sequence_completed_ = 0;
 folder_stopped_confirmations_ = 0;
 playback_finished_event_pending_ = false;
 playback_finished_event_track_ = 0;
 playback_monitor_active_ = true;
}
void DFPlayerController::FreezePlaybackTimerLocked(int64_t now_ms) {
 if (playback_segment_active_) {
  playback_elapsed_ms_ += std::max<int64_t>(0, now_ms - playback_segment_start_ms_);
  playback_segment_active_ = false;
 }
}
bool DFPlayerController::ReplayCurrentTrackLocked() {
 if (current_track_ <= 0) return false;
 const uint8_t command = current_folder_ > 0 ? 0x0F : 0x03;
 const uint16_t parameter = current_folder_ > 0 ? static_cast<uint16_t>((current_folder_ << 8) | current_track_) : static_cast<uint16_t>(current_track_);
 return SendCommandLocked(command, parameter, current_folder_ > 0);
}

// Some DFPlayer firmware revisions ignore the first control command after a
// track finishes. RIOT-OS documents a volume query (0x43) as the workaround.
bool DFPlayerController::PrepareControlAfterPlaybackEndLocked() {
 uint16_t current_volume = 0;
 if (!QueryLocked(0x43, current_volume) || current_volume > 30) {
  ESP_LOGE(TAG, "post-playback recovery: volume query 0x43 failed/invalid; refusing to send the next control command");
  return false;
 }
 ESP_LOGI(TAG, "TRACE t=%lld ms transition: 0x43 volume query confirmed=%u; BUSY=%s; waiting 100 ms",
          static_cast<long long>(esp_timer_get_time()/1000),current_volume,
          BusyStateName(busy_pin_configured_?gpio_get_level(kBusy):-1));
 vTaskDelay(pdMS_TO_TICKS(100));
 ESP_LOGI(TAG, "TRACE t=%lld ms transition: 100 ms wait complete; BUSY=%s",
          static_cast<long long>(esp_timer_get_time()/1000),
          BusyStateName(busy_pin_configured_?gpio_get_level(kBusy):-1));
 return true;
}

// Folder-count queries are deliberately forbidden while audio is playing.
// A confirmed cache hit needs no UART query and is safe in every playback state.
bool DFPlayerController::EnsureFolderTrackCountLocked(uint8_t folder, uint16_t& count,
                                                       bool& playing, bool& folder_not_found) {
 playing = false;
 folder_not_found = false;
 if (folder < 1 || folder > 99) return false;
 count = folder_track_cache_[folder];
 if (count > 0) return true;

 uint16_t raw_state = 0;
 if (!QueryLocked(0x42, raw_state)) return false;
 const uint8_t device = static_cast<uint8_t>(raw_state >> 8);
 const uint8_t state = static_cast<uint8_t>(raw_state & 0xFF);
 if (device != 0x02 || state > 2) return false;
 playback_state_ = state;
 if (state == 1) {
  playing = true;
  return false;
 }

 if (!QueryLocked(0x4E, count, static_cast<uint16_t>(folder), &folder_not_found)) return false;
 if (count > 0) folder_track_cache_[folder] = count;
 return true;
}
void DFPlayerController::DrainPlaybackEventsLocked() {
 if(playback_event_queue_==nullptr)return;
 uint16_t track=0;
 while(xQueueReceive(playback_event_queue_,&track,0)==pdTRUE){
  if(!folder_sequence_active_){ESP_LOGW(TAG,"0x3D event ignored: no active folder sequence (event_track=%u)",track);continue;}
  if(track!=0&&track!=static_cast<uint16_t>(current_track_)){ESP_LOGW(TAG,"0x3D event ignored: event track=%u does not match current folder=%02d track=%03d",track,current_folder_,current_track_);continue;}
  if(!playback_seen_playing_&&track==0){ESP_LOGW(TAG,"0x3D event ignored: track number unavailable before playback was confirmed");continue;}
  playback_finished_event_pending_=true;playback_finished_event_track_=track;
  ESP_LOGW(TAG,"0x3D event accepted into playback state machine: folder=%02d track=%03d",current_folder_,current_track_);
 }
}
void DFPlayerController::PlaybackMonitorTask(void* context) {
 auto* self = static_cast<DFPlayerController*>(context);
 bool short_confirmation_wait_used = false;
 for (;;) {
  self->MonitorPlayback();
  TickType_t delay_ticks = pdMS_TO_TICKS(1000);
  {
   std::unique_lock<std::timed_mutex> lock(self->mutex_, std::defer_lock);
   if (lock.try_lock_for(std::chrono::milliseconds(20))) {
    const bool awaiting_confirmation =
        self->folder_sequence_active_ && self->folder_stopped_confirmations_ == 1;
    if (awaiting_confirmation && !short_confirmation_wait_used) {
     delay_ticks = pdMS_TO_TICKS(250);
     short_confirmation_wait_used = true;
    } else if (!awaiting_confirmation) {
     short_confirmation_wait_used = false;
    }
   }
  }
  vTaskDelay(delay_ticks);
 }
}
bool DFPlayerController::RecoverModuleLocked() {
 ESP_LOGE(TAG,"DFPlayer appears hung, sending module reset");
 playback_finished_event_pending_=false;
 playback_finished_event_track_=0;
 if(!SendCommandLocked(0x0C,0,false)){ ESP_LOGE(TAG,"DFPlayer recovery failed: reset TX"); return false; }
 vTaskDelay(pdMS_TO_TICKS(1500));
 if(!SendCommandLocked(0x09,0x0002,false)){ ESP_LOGE(TAG,"DFPlayer recovery failed: TF select TX"); return false; }
 vTaskDelay(pdMS_TO_TICKS(200));
 if(!SendCommandLocked(0x06,static_cast<uint16_t>(volume_),false)){ ESP_LOGE(TAG,"DFPlayer recovery failed: volume TX"); return false; }
 vTaskDelay(pdMS_TO_TICKS(200));
 if(current_track_>0){
  const uint8_t command=current_folder_>0?0x0F:0x03;
  const uint16_t parameter=current_folder_>0?static_cast<uint16_t>((current_folder_<<8)|current_track_):static_cast<uint16_t>(current_track_);
  if(!SendCommandLocked(command,parameter,false)){ ESP_LOGE(TAG,"DFPlayer recovery failed: resume TX"); return false; }
  ESP_LOGW(TAG,"DFPlayer recovery resumed folder=%02d track=%03d",current_folder_,current_track_);
  playback_state_=1; playback_seen_playing_=false; playback_segment_active_=false;
  folder_stopped_confirmations_=0; playback_monitor_active_=true;
 }else{ playback_state_=0; ESP_LOGW(TAG,"DFPlayer recovery completed without resume: no current track"); }
 consecutive_status_query_failures_=0;
 return true;
}

void DFPlayerController::MonitorPlayback() {
 std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
 if (!lock.try_lock_for(std::chrono::milliseconds(20))) return;
 if (!playback_monitor_active_ || !initialized_ || sleeping_ || playback_state_ == 2) return;
 const int busy_before = busy_pin_configured_ ? gpio_get_level(kBusy) : -1;

 // Use the DFPlayer's documented 0x42 status query instead of assuming
 // the electrical polarity/timing of BUSY. Values observed on this module:
 // 0x0201=playing, 0x0202=paused, 0x0200=stopped.
 uint16_t raw_state = 0;
 const bool status_query_ok = QueryLocked(0x42, raw_state);
 DrainPlaybackEventsLocked();

 // A valid 0x3D event is a stronger end-of-track signal than 0x42 on
 // compatible modules that keep reporting 0x0201 after audio has ended.
 // The dedicated RX task places 0x3D events in a separate queue; drain it
 // after the query so event reception never competes with query responses.
 if (playback_finished_event_pending_) {
  const uint16_t event_track = playback_finished_event_track_;
  playback_finished_event_pending_ = false;
  playback_finished_event_track_ = 0;
  if (folder_sequence_active_ && playback_seen_playing_) {
   const int64_t event_now_ms = esp_timer_get_time() / 1000;
   FreezePlaybackTimerLocked(event_now_ms);
   if (current_track_ < folder_sequence_track_count_ && !PrepareControlAfterPlaybackEndLocked()) {
    folder_stopped_confirmations_ = 0;
    return;
   }
   ++folder_sequence_completed_;
   ESP_LOGW(TAG, "folder sequence accepted 0x3D finish event: event_track=%u current=%02d/%03d progress=%u/%u",
            event_track, current_folder_, current_track_,
            folder_sequence_completed_, folder_sequence_track_count_);
   if (current_track_ < folder_sequence_track_count_) {
    ++current_track_;
    const uint16_t next_parameter = static_cast<uint16_t>((current_folder_ << 8) | current_track_);
    if (!SendCommandLocked(0x0F, next_parameter, true)) {
     folder_sequence_active_ = false;
     playback_monitor_active_ = false;
     playback_state_ = 0;
     ESP_LOGE(TAG, "folder sequence stopped: failed to start next track after 0x3D event");
     return;
    }
    playback_state_ = 1;
    playback_seen_playing_ = false;
    playback_segment_active_ = false;
    folder_stopped_confirmations_ = 0;
    ESP_LOGI(TAG, "folder sequence advanced by 0x3D event: folder=%02d track=%03d",
             current_folder_, current_track_);
    return;
   }
   folder_sequence_active_ = false;
   folder_stopped_confirmations_ = 0;
   playback_state_ = 0;
   ESP_LOGI(TAG, "folder sequence completed all %u track(s) by 0x3D event; no stop command needed",
            folder_sequence_completed_);
   playback_monitor_active_ = false;
   return;
  }
  ESP_LOGW(TAG, "0x3D finish event ignored: no active folder sequence or current track not yet confirmed playing");
 }

 if (!status_query_ok) {
  const int busy_after = busy_pin_configured_ ? gpio_get_level(kBusy) : -1;
  ++consecutive_status_query_failures_;
  ESP_LOGW(TAG, "playback monitor: query 0x42 failed (%u/3 consecutive); BUSY=%s (before=%s)",
           consecutive_status_query_failures_, BusyStateName(busy_after), BusyStateName(busy_before));
  if(consecutive_status_query_failures_>=3){
   if(!RecoverModuleLocked()){
    ESP_LOGE(TAG,"DFPlayer module recovery failed; leaving system running for manual control");
    consecutive_status_query_failures_=0;
   }
  }
  return;
 }
 consecutive_status_query_failures_=0;
 const uint8_t device = static_cast<uint8_t>(raw_state >> 8);
 const uint8_t state = static_cast<uint8_t>(raw_state & 0xFF);
 const int busy_after = busy_pin_configured_ ? gpio_get_level(kBusy) : -1;
 if (device != 0x02 || state > 2) {
  ESP_LOGW(TAG, "playback monitor: unexpected 0x42 value=0x%04X; BUSY=%s (before=%s)", raw_state, BusyStateName(busy_after), BusyStateName(busy_before));
  return;
 }
 const char* state_label = state == 0 ? "stopped" : (state == 1 ? "playing" : "paused");
 ESP_LOGI(TAG, "playback monitor: 0x42=0x%04X (%s), BUSY=%s (before=%s)", raw_state, state_label, BusyStateName(busy_after), BusyStateName(busy_before));

 const int64_t now_ms = esp_timer_get_time() / 1000;
 if (state == 1) {
  playback_state_ = 1;
  if (folder_sequence_active_) folder_stopped_confirmations_ = 0;
  playback_seen_playing_ = true;
  if (!playback_segment_active_) {
   playback_segment_active_ = true;
   playback_segment_start_ms_ = now_ms;
  }
  return;
 }
 if (state == 2) {
  FreezePlaybackTimerLocked(now_ms);
  playback_state_ = 2;
  return;
 }

 // Ignore a stopped response until this play request has actually been
 // observed in the playing state. This prevents startup latency from being
 // mistaken for a completed track.
 playback_state_ = 0;
 if (!playback_seen_playing_) return;

 FreezePlaybackTimerLocked(now_ms);

 // A single stopped sample can be transient during a track boundary or
 // caused by a delayed UART response. Require two consecutive 0x42 stopped
 // samples before advancing a folder sequence.
 if (folder_sequence_active_) {
  if (folder_stopped_confirmations_ < 2) ++folder_stopped_confirmations_;
  if (folder_stopped_confirmations_ < 2) {
   ESP_LOGW(TAG, "folder sequence: first stopped sample for folder=%02d track=%03d; waiting for confirmation",
            current_folder_, current_track_);
   return;
  }
  if (current_track_ < folder_sequence_track_count_ && !PrepareControlAfterPlaybackEndLocked()) {
   folder_stopped_confirmations_ = 0;
   return;
  }
  ++folder_sequence_completed_;
  ESP_LOGI(TAG, "folder sequence track completed: folder=%02d track=%03d progress=%u/%u",
           current_folder_, current_track_, folder_sequence_completed_, folder_sequence_track_count_);
  if (current_track_ < folder_sequence_track_count_) {
   ++current_track_;
   const uint16_t next_parameter = static_cast<uint16_t>((current_folder_ << 8) | current_track_);
   if (!SendCommandLocked(0x0F, next_parameter, true)) {
    folder_sequence_active_ = false;
    playback_monitor_active_ = false;
    playback_state_ = 0;
    ESP_LOGE(TAG, "folder sequence stopped: failed to start next track");
    return;
   }
   playback_state_ = 1;
   playback_seen_playing_ = false;
   playback_segment_active_ = false;
   folder_stopped_confirmations_ = 0;
   ESP_LOGI(TAG, "folder sequence starting next track: folder=%02d track=%03d",
            current_folder_, current_track_);
   return;
  }

  folder_sequence_active_ = false;
  folder_stopped_confirmations_ = 0;
  playback_state_ = 0;
  ESP_LOGI(TAG, "folder sequence completed all %u track(s); no stop command needed",
           folder_sequence_completed_);
  playback_monitor_active_ = false;
  return;
 }

 if (completed_play_count_ < repeat_count_) ++completed_play_count_;
 ESP_LOGI(TAG, "track completion confirmed by 0x42 stopped state; completed=%u/%u",
          completed_play_count_, repeat_count_);

 if (completed_play_count_ >= repeat_count_) {
  // The decoder has already stopped; do not send a control command here.
  playback_state_ = 0;
  playback_monitor_active_ = false;
  ESP_LOGI(TAG, "finite playback completed; no stop command needed");
  return;
 }

 if (!PrepareControlAfterPlaybackEndLocked()) {
  --completed_play_count_;
  return;  // Retry after the next stopped-state poll.
 }
 if (!ReplayCurrentTrackLocked()) {
  playback_monitor_active_ = false;
  playback_state_ = 0;
  ESP_LOGE(TAG, "repeat playback restart command failed");
  return;
 }
 playback_state_ = 1;
 playback_seen_playing_ = false;
 ESP_LOGI(TAG, "restarting current track for repeat %u/%u",
          completed_play_count_ + 1, repeat_count_);
}
bool DFPlayerController::SendCommandLocked(uint8_t cmd,uint16_t p,bool feedback){
 if(!initialized_)return false;
 uint8_t hi=p>>8,lo=p&255,fb=feedback?1:0;
 uint16_t sum=static_cast<uint16_t>(0U-(kVersion+kLength+cmd+fb+hi+lo));
 std::array<uint8_t,10> f={kStart,kVersion,kLength,cmd,fb,hi,lo,
  static_cast<uint8_t>(sum>>8),static_cast<uint8_t>(sum&255),kEnd};
 int n=uart_write_bytes(kUart,f.data(),f.size());
 if(n!=static_cast<int>(f.size())){last_status_="failed";last_confirmed_=false;return false;}
 const int tx_busy = busy_pin_configured_ ? gpio_get_level(kBusy) : -1;
 ESP_LOGI(TAG,"TRACE t=%lld ms TX cmd=0x%02X feedback=%u param=0x%04X BUSY=%s frame:",
          static_cast<long long>(esp_timer_get_time()/1000),cmd,fb,p,BusyStateName(tx_busy));
 ESP_LOG_BUFFER_HEX(TAG,f.data(),f.size());
 esp_err_t tx_wait=uart_wait_tx_done(kUart,pdMS_TO_TICKS(100));
 if(tx_wait!=ESP_OK){ESP_LOGW(TAG,"uart_wait_tx_done: %s",esp_err_to_name(tx_wait));}
 last_status_="sent";last_confirmed_=false;return true;
}
void DFPlayerController::UartRxTask(void* context) {
 auto* self=static_cast<DFPlayerController*>(context); self->UartRxLoop(); vTaskDelete(nullptr);
}
void DFPlayerController::UartRxLoop() {
 std::array<uint8_t,10> frame{}; size_t used=0; std::array<uint8_t,64> input{};
 for(;;) {
  const int count=uart_read_bytes(kUart,input.data(),input.size(),pdMS_TO_TICKS(20));
  if(count<=0) continue;
  for(int i=0;i<count;++i) {
   const uint8_t byte=input[static_cast<size_t>(i)];
   if(used==0){if(byte==kStart)frame[used++]=byte;continue;}
   frame[used++]=byte;
   if(used==2&&frame[1]!=kVersion){used=(byte==kStart)?1:0;if(used)frame[0]=byte;continue;}
   if(used==3&&frame[2]!=kLength){used=(byte==kStart)?1:0;if(used)frame[0]=byte;continue;}
   if(used<frame.size())continue;
   const uint16_t sum=static_cast<uint16_t>(0U-(frame[1]+frame[2]+frame[3]+frame[4]+frame[5]+frame[6]));
   const bool valid=frame[0]==kStart&&frame[1]==kVersion&&frame[2]==kLength&&frame[9]==kEnd&&frame[7]==static_cast<uint8_t>(sum>>8)&&frame[8]==static_cast<uint8_t>(sum&0xFF);
   if(!valid){
    ++rx_invalid_frames_;size_t restart=1;while(restart<frame.size()&&frame[restart]!=kStart)++restart;
    if(restart<frame.size()){used=frame.size()-restart;std::memmove(frame.data(),frame.data()+restart,used);}else used=0;
    continue;
   }
   ++rx_valid_frames_;
   const uint16_t rx_parameter=static_cast<uint16_t>((static_cast<uint16_t>(frame[5])<<8)|frame[6]);
   ESP_LOGI(TAG,"TRACE t=%lld ms RX cmd=0x%02X feedback=%u param=0x%04X BUSY=%s frame:",
            static_cast<long long>(esp_timer_get_time()/1000),frame[3],frame[4],rx_parameter,
            BusyStateName(busy_pin_configured_?gpio_get_level(kBusy):-1));
   ESP_LOG_BUFFER_HEX(TAG,frame.data(),frame.size());
   if(frame[3]==0x3D){
    const uint16_t track=static_cast<uint16_t>((static_cast<uint16_t>(frame[5])<<8)|frame[6]);++rx_event_frames_;
    if(playback_event_queue_==nullptr||xQueueSend(playback_event_queue_,&track,0)!=pdTRUE){
     ++rx_event_queue_drops_;ESP_LOGW(TAG,"RX 0x3D event queue full; dropped track=%u (total drops=%u)",track,(unsigned)rx_event_queue_drops_.load());
    }else{ESP_LOGW(TAG,"RX valid 0x3D PLAYBACK FINISHED event, track=%u",track);ESP_LOG_BUFFER_HEX(TAG,frame.data(),frame.size());}
   }else{
    UartResponse response{};std::copy(frame.begin(),frame.end(),response.frame.begin());
    if(uart_response_queue_==nullptr||xQueueSend(uart_response_queue_,&response,0)!=pdTRUE){
     ++rx_response_queue_drops_;ESP_LOGW(TAG,"UART response queue full; dropped command=0x%02X total drops=%u",frame[3],(unsigned)rx_response_queue_drops_.load());
    }
   }
   used=0;
  }
 }
}
bool DFPlayerController::QueryLocked(uint8_t cmd,uint16_t& value,uint16_t parameter,bool* folder_not_found) {
 if(uart_response_queue_==nullptr||uart_rx_task_==nullptr){ESP_LOGE(TAG,"query 0x%02X refused: UART RX task/response queue is not ready",cmd);return false;}
 UartResponse stale{};unsigned stale_count=0;
 while(xQueueReceive(uart_response_queue_,&stale,0)==pdTRUE)++stale_count;
 if(stale_count)ESP_LOGW(TAG,"query 0x%02X discarded %u stale queued response(s)",cmd,stale_count);
 ESP_LOGI(TAG,"TX query 0x%02X feedback=1, timeout=%u ms",cmd,(unsigned)kResponseMs);
 if(!SendCommandLocked(cmd,parameter,true)){ESP_LOGE(TAG,"TX query 0x%02X failed",cmd);return false;}
 const int64_t deadline=esp_timer_get_time()+static_cast<int64_t>(kResponseMs)*1000;
 while(esp_timer_get_time()<deadline){
  const int64_t remaining=deadline-esp_timer_get_time();
  const TickType_t ticks=std::max<TickType_t>(1,pdMS_TO_TICKS(static_cast<uint32_t>((remaining+999)/1000)));
  UartResponse response{};if(xQueueReceive(uart_response_queue_,&response,ticks)!=pdTRUE)break;
  const auto& frame=response.frame;const uint8_t response_command=frame[3];
  if(response_command==0x41){ESP_LOGI(TAG,"RX query 0x%02X: generic ACK 0x41; waiting for query result",cmd);continue;}
  const bool expected=response_command==cmd,folder_error=cmd==0x4E&&response_command==0x40;
  if(!expected&&!folder_error){ESP_LOGW(TAG,"RX query 0x%02X ignored unrelated response command=0x%02X",cmd,response_command);continue;}
  const uint16_t result=static_cast<uint16_t>((static_cast<uint16_t>(frame[5])<<8)|frame[6]);
  if(folder_error){ESP_LOGW(TAG,"RX folder-count query 0x4E error response=0x%04X",result);if(result==0x0006&&folder_not_found)*folder_not_found=true;return false;}
  value=result;ESP_LOGI(TAG,"RX query 0x%02X matched response value=0x%04X (%u)",cmd,value,value);return true;
 }
 ESP_LOGW(TAG,"RX query 0x%02X timeout after %u ms; valid=%u invalid=%u events=%u event_drops=%u response_drops=%u",cmd,(unsigned)kResponseMs,(unsigned)rx_valid_frames_.load(),(unsigned)rx_invalid_frames_.load(),(unsigned)rx_event_frames_.load(),(unsigned)rx_event_queue_drops_.load(),(unsigned)rx_response_queue_drops_.load());
 return false;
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
std::string DFPlayerController::Play(uint16_t t, uint8_t repeat_count){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\",\"message\":\"本地播放器正忙\"}";
 last_command_="play";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(t<1||t>3000)return ResultLocked("rejected",false,"根目录曲目编号必须为1到3000","local_player_command_rejected");
 if(repeat_count<1||repeat_count>99)return ResultLocked("rejected",false,"播放次数必须为1到99","local_player_command_rejected");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 if(!SendCommandLocked(0x03,t))return ResultLocked("failed",false,"播放命令发送失败","local_player_command_failed");
 current_track_=t;current_folder_=0;playback_state_=1;StartPlaybackTrackingLocked(repeat_count);
 return ResultLocked("sent",false,"根目录播放命令已发送；有限次数与播放时间按DFPlayer状态查询估算");
}
std::string DFPlayerController::PlayFolder(uint8_t folder,uint8_t track,uint8_t repeat_count){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\",\"message\":\"本地播放器正忙\"}";
 last_command_="play_folder";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(folder<1||folder>99)return ResultLocked("rejected",false,"文件夹编号必须为01到99","local_player_command_rejected");
 if(track==0)return ResultLocked("rejected",false,"文件夹内曲目编号必须为001到255","local_player_command_rejected");
 if(repeat_count<1||repeat_count>99)return ResultLocked("rejected",false,"播放次数必须为1到99","local_player_command_rejected");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 const uint16_t parameter=static_cast<uint16_t>((static_cast<uint16_t>(folder)<<8)|track);
 ESP_LOGI(TAG,"play folder=%02u track=%03u using command 0x0F parameter=0x%04X",folder,track,parameter);
 // Query volume before selecting a file. This is the documented workaround
 // for modules that ignore the first control command after track completion.
 if(!PrepareControlAfterPlaybackEndLocked())return ResultLocked("timeout",false,"播放前音量查询失败，未发送文件夹播放命令","local_player_command_timeout");
 if(!SendCommandLocked(0x0F,parameter,true))return ResultLocked("failed",false,"文件夹播放命令发送失败","local_player_command_failed");
 current_folder_=folder;current_track_=track;playback_state_=1;StartPlaybackTrackingLocked(repeat_count);
 return ResultLocked("sent",false,"文件夹播放命令已发送；有限次数与播放时间按DFPlayer状态查询估算");
}
std::string DFPlayerController::PlayFolderAll(uint8_t folder){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))
  return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\",\"message\":\"本地播放器正忙\"}";
 last_command_="play_folder_all";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(folder<1||folder>99)return ResultLocked("rejected",false,"文件夹编号必须为01到99","local_player_command_rejected");
 const int card=CheckCardLocked();
 if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");
 if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");

 uint16_t track_count=0;
 bool playing=false, folder_not_found=false;
 if(!EnsureFolderTrackCountLocked(folder,track_count,playing,folder_not_found)){
  if(playing)return ResultLocked("error",false,"该目录曲目数量尚未缓存，当前正在播放；为避免干扰播放，本次不查询0x4E","track_count_not_cached_while_playing");
  if(folder_not_found)return ResultLocked("not_found",true,"TF卡中不存在该编号文件夹或文件夹内没有可识别曲目","local_player_folder_not_found");
  return ResultLocked("timeout",false,"查询指定文件夹曲目数量失败","local_player_command_timeout");
 }
 if(track_count==0)return ResultLocked("error",true,"指定文件夹没有可播放曲目","local_player_empty_folder");
 if(track_count>255)return ResultLocked("error",true,"目录曲目数量超过文件夹播放命令支持的范围","local_player_folder_track_limit");

 const uint16_t parameter=static_cast<uint16_t>((static_cast<uint16_t>(folder)<<8)|1);
 ESP_LOGI(TAG,"play all folder tracks in order: folder=%02u count=%u; starting track 001",
          folder,track_count);
 // Query volume before the first play command, following the RIOT-OS
 // workaround for modules that ignore control commands after track completion.
 if(!PrepareControlAfterPlaybackEndLocked())
  return ResultLocked("timeout",false,"连续播放启动前音量查询失败，未发送播放命令","local_player_command_timeout");
 if(!SendCommandLocked(0x0F,parameter,true))
  return ResultLocked("failed",false,"文件夹顺序播放启动命令发送失败","local_player_command_failed");

 current_folder_=folder;
 current_track_=1;
 playback_state_=1;
 StartPlaybackTrackingLocked(1);
 folder_sequence_active_=true;
 folder_sequence_track_count_=track_count;
 folder_sequence_completed_=0;
 folder_stopped_confirmations_=0;
 char result[320];
 std::snprintf(result,sizeof(result),
  "{\"status\":\"sent\",\"confirmed\":false,\"folder\":%u,\"track_count\":%u,\"current_track\":1,\"playback_mode\":\"folder_sequence\",\"message\":\"已开始按顺序播放该文件夹全部歌曲；每首结束后自动播放下一首\"}",
  folder,track_count);
 last_status_="sent";
 last_confirmed_=false;
 return result;
}
std::string DFPlayerController::QueryFolderCount(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"message\":\"本地播放器正忙\"}";
 last_command_="folder_count";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 uint16_t raw_state=0;
 if(!QueryLocked(0x42,raw_state))return ResultLocked("timeout",false,"无法确认播放器状态，未执行目录数量扫描","local_player_command_timeout");
 const uint8_t state_device=static_cast<uint8_t>(raw_state>>8);
 const uint8_t player_state=static_cast<uint8_t>(raw_state&0xFF);
 if(state_device!=0x02||player_state>2)return ResultLocked("error",false,"播放器返回了无法识别的状态，未执行目录数量扫描","local_player_command_failed");
 playback_state_=player_state;
 if(player_state==1)return ResultLocked("error",false,"当前正在播放，暂不扫描目录数量；停止或暂停后再查询","folder_count_scan_while_playing");
 uint16_t count=0;
 for(uint8_t folder=1;folder<=99;++folder){
  uint16_t track_count=folder_track_cache_[folder];bool folder_not_found=false;
  if(track_count==0&&!QueryLocked(0x4E,track_count,folder,&folder_not_found)){
   if(folder_not_found){
    count=static_cast<uint16_t>(folder-1);
    char result[256];
    std::snprintf(result,sizeof(result),"{\"status\":\"confirmed\",\"confirmed\":true,\"folder_count\":%u,\"message\":\"已通过逐个查询文件夹曲目数量确认TF卡文件夹总数\"}",count);
    last_status_="confirmed";last_confirmed_=true;
    return result;
   }
   last_status_="timeout";last_confirmed_=false;
   return ResultLocked("timeout",false,"查询TF卡文件夹数量时通信失败","local_player_command_timeout");
  }
  if(track_count==0){
   count=static_cast<uint16_t>(folder-1);
   char result[256];
   std::snprintf(result,sizeof(result),"{\"status\":\"confirmed\",\"confirmed\":true,\"folder_count\":%u,\"message\":\"已通过逐个查询文件夹曲目数量确认TF卡文件夹总数\"}",count);
   last_status_="confirmed";last_confirmed_=true;
   return result;
  }
  folder_track_cache_[folder]=track_count;
  count=folder;
 }
 char result[256];
 std::snprintf(result,sizeof(result),"{\"status\":\"confirmed\",\"confirmed\":true,\"folder_count\":%u,\"message\":\"已查询到编号连续的TF卡文件夹\"}",count);
 last_status_="confirmed";last_confirmed_=true;
 return result;
}
std::string DFPlayerController::QueryFolderTrackCount(uint8_t folder){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"message\":\"本地播放器正忙\"}";
 last_command_="folder_tracks";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(folder<1||folder>99)return ResultLocked("rejected",false,"文件夹编号必须为01到99","local_player_command_rejected");
 uint16_t count=0;bool playing=false,folder_not_found=false;
 if(!EnsureFolderTrackCountLocked(folder,count,playing,folder_not_found)){
  if(playing)return ResultLocked("error",false,"该目录曲目数量尚未缓存，当前正在播放；未发送0x4E","track_count_not_cached_while_playing");
  if(folder_not_found){
   last_status_="not_found";last_confirmed_=true;
   char missing[256];
   std::snprintf(missing,sizeof(missing),"{\"status\":\"not_found\",\"confirmed\":true,\"folder\":%u,\"track_count\":0,\"code\":\"local_player_folder_not_found\",\"message\":\"TF卡中不存在该编号文件夹或文件夹内没有可识别曲目\"}",folder);
   return missing;
  }
  last_status_="timeout";last_confirmed_=false;
  return ResultLocked("timeout",false,"查询指定文件夹曲目数量通信失败","local_player_command_timeout");
 }
 char result[256];
 std::snprintf(result,sizeof(result),"{\"status\":\"confirmed\",\"confirmed\":true,\"folder\":%u,\"track_count\":%u,\"message\":\"指定文件夹曲目数量查询成功\"}",folder,count);
 last_status_="confirmed";last_confirmed_=true;
 return result;
}
std::string DFPlayerController::TogglePlayPause(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 uint16_t raw_state=0;
 if(!QueryLocked(0x42,raw_state))return ResultLocked("timeout",false,"无法读取DFPlayer播放状态","local_player_command_timeout");
 const uint8_t state_device=static_cast<uint8_t>(raw_state>>8);
 const uint8_t state=static_cast<uint8_t>(raw_state&0xFF);
 if(state_device!=0x02||state>2)return ResultLocked("error",false,"DFPlayer返回了无法识别的设备或播放状态","local_player_command_failed");
 playback_state_=static_cast<int>(state);
 if(state==1){
  last_command_="pause";
  if(!SendCommandLocked(0x0E,0))return ResultLocked("failed",false,"暂停命令发送失败","local_player_command_failed");
  FreezePlaybackTimerLocked(esp_timer_get_time()/1000);
  playback_state_=2;
  return ResultLocked("sent",false,"暂停命令已发送，播放计时已冻结");
 }
 if(state==2){
  last_command_="resume";
  if(!SendCommandLocked(0x0D,0))return ResultLocked("failed",false,"继续命令发送失败","local_player_command_failed");
  playback_state_=1;
  return ResultLocked("sent",false,"继续命令已发送，播放计时将继续累计");
 }
 if(current_track_>0){
  last_command_="play";
  const uint8_t command=current_folder_>0?0x0F:0x03;
  const uint16_t parameter=current_folder_>0?static_cast<uint16_t>((current_folder_<<8)|current_track_):static_cast<uint16_t>(current_track_);
  if(!SendCommandLocked(command,parameter))return ResultLocked("failed",false,"重新播放命令发送失败","local_player_command_failed");
  playback_state_=1;StartPlaybackTrackingLocked(1);
  return ResultLocked("sent",false,"已从上次曲目重新开始播放");
 }
 return ResultLocked("error",false,"播放器当前已停止，没有可继续的上一首曲目","local_player_nothing_to_resume");
}
std::string DFPlayerController::Pause(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="pause";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(!SendCommandLocked(0x0E,0))return ResultLocked("failed",false,"暂停命令发送失败","local_player_command_failed");
 FreezePlaybackTimerLocked(esp_timer_get_time()/1000);
 playback_state_=2;return ResultLocked("sent",false,"暂停命令已发送，播放计时已冻结");
}
std::string DFPlayerController::Resume(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="resume";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 const bool restart=playback_state_==0&&current_track_>0;
 const uint8_t command=restart?(current_folder_>0?0x0F:0x03):0x0D;
 const uint16_t parameter=restart?(current_folder_>0?static_cast<uint16_t>((current_folder_<<8)|current_track_):static_cast<uint16_t>(current_track_)):0;
 if(!SendCommandLocked(command,parameter))return ResultLocked("failed",false,"继续播放命令发送失败","local_player_command_failed");
 if(restart)StartPlaybackTrackingLocked(1);
 playback_state_=1;
 return ResultLocked("sent",false,restart?"已从上次曲目重新开始播放":"继续播放命令已发送，播放计时将继续累计");
}
std::string DFPlayerController::Stop(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="stop";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(!SendCommandLocked(0x16,0))return ResultLocked("failed",false,"停止命令发送失败","local_player_command_failed");
 FreezePlaybackTimerLocked(esp_timer_get_time()/1000);
 playback_monitor_active_=false;playback_state_=0;
 folder_sequence_active_=false;folder_sequence_track_count_=0;folder_sequence_completed_=0;
 return ResultLocked("sent",false,"停止命令已发送，保留上一首曲目供再次继续");
}
std::string DFPlayerController::Next(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="next";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(current_folder_>0){
  uint16_t folder_count=0;bool playing=false,folder_not_found=false;
  if(!EnsureFolderTrackCountLocked(static_cast<uint8_t>(current_folder_),folder_count,playing,folder_not_found)){
   if(playing)return ResultLocked("error",false,"当前目录曲目数量尚未缓存且播放器正在播放；未发送0x4E","track_count_not_cached_while_playing");
   if(folder_not_found)return ResultLocked("not_found",true,"当前文件夹不存在","local_player_folder_not_found");
   return ResultLocked("timeout",false,"无法安全取得当前文件夹曲目数量","local_player_command_timeout");
  }
  if(folder_count==0)return ResultLocked("error",true,"当前文件夹没有可播放曲目","local_player_empty_folder");
  current_track_=current_track_>0?current_track_%folder_count+1:1;
  const uint16_t parameter=static_cast<uint16_t>((current_folder_<<8)|current_track_);
  if(!SendCommandLocked(0x0F,parameter,true))return ResultLocked("failed",false,"文件夹下一首播放命令发送失败","local_player_command_failed");
 }else{
  if(!SendCommandLocked(0x01,0))return ResultLocked("failed",false,"下一首命令发送失败","local_player_command_failed");
  if(current_track_>0&&last_device_count_>0)current_track_=current_track_%last_device_count_+1;
 }
 playback_state_=1;StartPlaybackTrackingLocked(1);return ResultLocked("sent",false,"下一首播放命令已发送");
}
std::string DFPlayerController::Previous(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="previous";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(current_folder_>0){
  uint16_t folder_count=0;bool playing=false,folder_not_found=false;
  if(!EnsureFolderTrackCountLocked(static_cast<uint8_t>(current_folder_),folder_count,playing,folder_not_found)){
   if(playing)return ResultLocked("error",false,"当前目录曲目数量尚未缓存且播放器正在播放；未发送0x4E","track_count_not_cached_while_playing");
   if(folder_not_found)return ResultLocked("not_found",true,"当前文件夹不存在","local_player_folder_not_found");
   return ResultLocked("timeout",false,"无法安全取得当前文件夹曲目数量","local_player_command_timeout");
  }
  if(folder_count==0)return ResultLocked("error",true,"当前文件夹没有可播放曲目","local_player_empty_folder");
  current_track_=current_track_>1?current_track_-1:folder_count;
  const uint16_t parameter=static_cast<uint16_t>((current_folder_<<8)|current_track_);
  if(!SendCommandLocked(0x0F,parameter,true))return ResultLocked("failed",false,"文件夹上一首播放命令发送失败","local_player_command_failed");
 }else{
  if(!SendCommandLocked(0x02,0))return ResultLocked("failed",false,"上一首命令发送失败","local_player_command_failed");
  if(current_track_>1)current_track_--;else if(last_device_count_>0)current_track_=last_device_count_;
 }
 playback_state_=1;StartPlaybackTrackingLocked(1);return ResultLocked("sent",false,"上一首播放命令已发送");
}
std::string DFPlayerController::SetVolume(int v){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="volume";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 if(v<0||v>30)return ResultLocked("rejected",false,"音量范围必须为0到30","local_player_command_rejected");
 if(!SendCommandLocked(0x06,v))return ResultLocked("failed",false,"音量命令发送失败","local_player_command_failed");
 volume_=v;Settings s("dfplayer",true);s.SetInt("volume",v);return ResultLocked("sent",false,"音量命令已发送，尚未收到播放器确认");
}
std::string DFPlayerController::Sleep(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="sleep";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 // Stop playback first, then enter the DFPlayer low-power state.
 if(!SendCommandLocked(0x16,0))return ResultLocked("failed",false,"休眠前停止播放命令发送失败","local_player_command_failed");
 FreezePlaybackTimerLocked(esp_timer_get_time()/1000);
 playback_monitor_active_=false;playback_state_=0;
 folder_sequence_active_=false;folder_sequence_track_count_=0;folder_sequence_completed_=0;
 if(!SendCommandLocked(0x0A,0))return ResultLocked("failed",false,"DFPlayer休眠命令发送失败","local_player_command_failed");
 sleeping_=true;
 return ResultLocked("sent",false,"已发送停止和休眠命令；请观察电流表变化");
}
std::string DFPlayerController::Wake(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="wake";if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(!SendCommandLocked(0x0B,0))return ResultLocked("failed",false,"DFPlayer唤醒命令发送失败","local_player_command_failed");
 // Allow the module to leave sleep before querying its TF card.
 vTaskDelay(pdMS_TO_TICKS(1000));
 sleeping_=false;
 folder_track_cache_.fill(0);  // Rebuild folder metadata after the module wakes.
 uint16_t file_count=0;
 if(!QueryLocked(0x48,file_count)){
  last_status_="timeout";last_confirmed_=false;
  return ResultLocked("sent",false,"已发送唤醒命令，但尚未收到有效TF卡响应","local_player_command_timeout");
 }
 last_device_count_=file_count;tf_card_present_=file_count>0;
 last_status_="confirmed";last_confirmed_=true;
 return ResultLocked("confirmed",true,tf_card_present_?"DFPlayer已唤醒并重新识别TF卡":"DFPlayer已响应，但TF卡为空或未识别");
}
std::string DFPlayerController::Status(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="status";
 int busy=busy_pin_configured_?gpio_get_level(kBusy):-1;
 ESP_LOGI(TAG,"status request: BUSY=%s (active-low convention)",BusyStateName(busy));
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 ESP_LOGI(TAG,"UART RX stats: valid=%u invalid=%u finish_events=%u event_queue_drops=%u response_queue_drops=%u",(unsigned)rx_valid_frames_.load(),(unsigned)rx_invalid_frames_.load(),(unsigned)rx_event_frames_.load(),(unsigned)rx_event_queue_drops_.load(),(unsigned)rx_response_queue_drops_.load());
 if(sleeping_){char sleeping[192];std::snprintf(sleeping,sizeof(sleeping),"{\"status\":\"sleep_command_sent\",\"confirmed\":false,\"initialized\":true,\"sleeping\":true,\"busy_state\":\"%s\",\"message\":\"已发送休眠命令；请以电流表判断实际功耗变化\"}",BusyStateName(busy));return sleeping;}
 uint16_t file_count=0,raw_state=0,tf_current_track=0;
 if(!QueryLocked(0x48,file_count)){last_status_="timeout";last_confirmed_=false;char timeout[256];std::snprintf(timeout,sizeof(timeout),"{\"status\":\"timeout\",\"confirmed\":false,\"busy_state\":\"%s\",\"code\":\"local_player_command_timeout\",\"message\":\"查询TF卡歌曲数量超时\"}",BusyStateName(busy));return timeout;}
 last_device_count_=file_count;tf_card_present_=file_count>0;
 if(!tf_card_present_){char no_card[256];std::snprintf(no_card,sizeof(no_card),"{\"status\":\"error\",\"confirmed\":true,\"initialized\":true,\"tf_card_present\":false,\"busy_state\":\"%s\",\"code\":\"local_player_no_tf_card\",\"message\":\"DFPlayer未检测到TF卡\"}",BusyStateName(busy));return no_card;}
 if(!QueryLocked(0x42,raw_state)){
  last_player_state_=-1;last_status_="partial";last_confirmed_=false;
  char partial[384];std::snprintf(partial,sizeof(partial),"{\"status\":\"partial\",\"confirmed\":false,\"initialized\":true,\"tf_card_present\":true,\"tf_file_count\":%u,\"player_state\":-1,\"busy_state\":\"%s\",\"message\":\"TF卡正常，但读取播放状态失败\"}",file_count,BusyStateName(busy));return partial;
 }
 const uint8_t state_device=static_cast<uint8_t>(raw_state>>8);
 const uint8_t state=static_cast<uint8_t>(raw_state&0xFF);
 if(state_device!=0x02||state>2){
  last_player_state_=-1;last_status_="partial";last_confirmed_=false;
  char partial[384];std::snprintf(partial,sizeof(partial),"{\"status\":\"partial\",\"confirmed\":false,\"initialized\":true,\"tf_card_present\":true,\"tf_file_count\":%u,\"player_state\":-1,\"busy_state\":\"%s\",\"message\":\"TF卡正常，但播放器返回了无法识别的状态\"}",file_count,BusyStateName(busy));return partial;
 }
 playback_state_=static_cast<int>(state);last_player_state_=static_cast<int>(state);
 if(state==2)FreezePlaybackTimerLocked(esp_timer_get_time()/1000);
 // During a folder sequence, current_folder_/current_track_ are maintained
 // by the controller. Avoid an unnecessary 0x4C query that can leave a late
 // UART response to interfere with the 0x42 playback monitor.
 if(!folder_sequence_active_&&QueryLocked(0x4C,tf_current_track)&&tf_current_track>0&&current_folder_==0)current_track_=tf_current_track;
 // Do not issue 0x4F on every status request: this module only returns the generic 0x41 ACK, not a folder-count response.
 busy=busy_pin_configured_?gpio_get_level(kBusy):-1;
 const bool module_reports_playing = state == 1;
 const bool playback_confirmed = module_reports_playing && busy == 0;
 const char* state_label=state==0?"stopped":(state==1?(playback_confirmed?"playing_confirmed":"playing_unverified"):"paused");
 ESP_LOGI(TAG,"status response: DFPlayer 0x42=0x%04X (%s), module_reports_playing=%s, BUSY=%s",raw_state,state_label,module_reports_playing?"true":"false",BusyStateName(busy));
 const int64_t now_ms=esp_timer_get_time()/1000;
 const int64_t elapsed_ms=playback_elapsed_ms_+(playback_segment_active_?std::max<int64_t>(0,now_ms-playback_segment_start_ms_):0);
 const int remaining=std::max<int>(0,static_cast<int>(repeat_count_)-static_cast<int>(completed_play_count_));
 const int current_repeat=(state==1||state==2)?std::min<int>(repeat_count_,completed_play_count_+1):completed_play_count_;
 char b[1024];std::snprintf(b,sizeof(b),"{\"status\":\"confirmed\",\"confirmed\":true,\"initialized\":true,\"tf_card_present\":true,\"tf_file_count\":%u,\"folder_count_confirmed\":false,\"folder_count\":-1,\"player_state\":%u,\"player_state_label\":\"%s\",\"module_reports_playing\":%s,\"playback_confirmed\":%s,\"is_playing\":%s,\"current_folder\":%d,\"current_track\":%d,\"current_folder_track\":%d,\"current_tf_track_index\":%u,\"folder_sequence_active\":%s,\"folder_sequence_track_count\":%u,\"folder_sequence_completed\":%u,\"busy_state\":\"%s\",\"playback_elapsed_seconds_estimate\":%lld,\"repeat_count\":%u,\"completed_play_count\":%u,\"current_repeat_index\":%d,\"remaining_play_count\":%d,\"progress_is_estimate\":true,\"volume\":%d,\"last_command\":\"status\"}",file_count,state,state_label,module_reports_playing?"true":"false",playback_confirmed?"true":"false",playback_confirmed?"true":"false",current_folder_,current_track_,current_folder_>0?current_track_:0,tf_current_track,folder_sequence_active_?"true":"false",folder_sequence_track_count_,folder_sequence_completed_,BusyStateName(busy),static_cast<long long>(elapsed_ms/1000),repeat_count_,completed_play_count_,current_repeat,remaining,volume_);
 last_status_="confirmed";last_confirmed_=true;return b;
}
