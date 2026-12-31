#include "dfplayer_controller.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <utility>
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
constexpr uint8_t kBusyMismatchRecoverySamples=5;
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
void DFPlayerController::SetPlaybackObserver(PlaybackObserver observer) {
 std::unique_lock<std::timed_mutex> lock(mutex_,std::defer_lock);
 if(!lock.try_lock_for(std::chrono::milliseconds(kLockMs)))return;
 playback_observer_=std::move(observer);
}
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
 player_reported_state_=-1; current_track_=0;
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
 player_reported_state_=-1; player_state_valid_=false; playback_confirmed_=false;
 monitor_paused_=false; last_control_paused_=false; last_control_stopped_=false; sequence_fault_=false;
 folder_sequence_state_=FolderSequenceState::kIdle; target_track_valid_=true;
 if(playback_event_queue_!=nullptr){uint16_t stale=0;while(xQueueReceive(playback_event_queue_,&stale,0)==pdTRUE){}}
 repeat_count_=std::clamp<uint8_t>(repeat_count,1,99);
 completed_play_count_=0;playback_elapsed_ms_=0;playback_segment_start_ms_=0;
 playback_segment_active_=false;playback_seen_playing_=false;
 folder_sequence_active_=false;folder_sequence_track_count_=0;folder_sequence_completed_=0;
 folder_sequence_repeat_count_=1;folder_sequence_completed_rounds_=0;
 folder_sequence_tracks_.fill(DFPlayerTrackRef{});folder_sequence_index_=0;folder_sequence_attempts_=0;folder_sequence_start_deadline_ms_=0;folder_sequence_skipped_=0;
 folder_stopped_confirmations_=0;busy_state_mismatch_samples_=0;busy_mismatch_recovery_attempted_=false;playback_finished_event_pending_=false;playback_finished_event_track_=0;
 stats_completion_event_consumed_=false;
 playback_monitor_active_=true;
}
void DFPlayerController::ClearFolderSequenceEventsLocked() {
 playback_finished_event_pending_=false;playback_finished_event_track_=0;
 if(playback_event_queue_!=nullptr){uint16_t stale=0;while(xQueueReceive(playback_event_queue_,&stale,0)==pdTRUE){}}
}
void DFPlayerController::FailFolderSequenceLocked(const char* reason) {
 const int64_t now_ms=esp_timer_get_time()/1000;
 if(playback_seen_playing_||playback_segment_active_||monitor_paused_)
  NotifyPlaybackObserverLocked(PlaybackEventType::kStopped,now_ms);
 FreezePlaybackTimerLocked(now_ms);
 folder_sequence_active_=false;playback_monitor_active_=false;monitor_paused_=false;
 folder_sequence_state_=FolderSequenceState::kFault;sequence_fault_=true;
 playback_confirmed_=false;player_state_valid_=false;player_reported_state_=-1;
 playback_seen_playing_=false;playback_segment_active_=false;folder_stopped_confirmations_=0;
 target_track_valid_=false;current_track_=0;current_folder_=-1;last_control_paused_=false;last_control_stopped_=false;
 ClearFolderSequenceEventsLocked();
 ESP_LOGE(TAG,"folder sequence entered FAULT: %s; automatic advance disabled",reason?reason:"unspecified");
}
const char* DFPlayerController::FolderSequenceStateNameLocked() const {
 switch(folder_sequence_state_){
  case FolderSequenceState::kIdle:return "IDLE";
  case FolderSequenceState::kStarting:return "STARTING";
  case FolderSequenceState::kActive:return "ACTIVE";
  case FolderSequenceState::kRecovering:return "RECOVERING";
  case FolderSequenceState::kFault:return "FAULT";
  case FolderSequenceState::kCompleted:return "COMPLETED";
 }
 return "UNKNOWN";
}
void DFPlayerController::FreezePlaybackTimerLocked(int64_t now_ms) {
 if (playback_segment_active_) {
  playback_elapsed_ms_ += std::max<int64_t>(0, now_ms - playback_segment_start_ms_);
  playback_segment_active_ = false;
 }
}
void DFPlayerController::NotifyPlaybackObserverLocked(PlaybackEventType type, int64_t now_ms) {
 if(!playback_observer_||current_folder_<=0||current_folder_>99||
    current_track_<=0||current_track_>255)return;
 const PlaybackEvent event{type,static_cast<uint8_t>(current_folder_),
                           static_cast<uint16_t>(current_track_),
                           static_cast<uint64_t>(std::max<int64_t>(0,now_ms)),
                           current_playback_stats_excluded_};
 // Observer contract: enqueue only; never call back into DFPlayer or perform file I/O here.
 playback_observer_(event);
}
bool DFPlayerController::ReplayCurrentTrackLocked() {
 if (current_track_ <= 0) return false;
 const uint8_t command = current_folder_ > 0 ? 0x0F : 0x03;
 const uint16_t parameter = current_folder_ > 0 ? static_cast<uint16_t>((current_folder_ << 8) | current_track_) : static_cast<uint16_t>(current_track_);
 const bool sent = SendCommandLocked(command, parameter, current_folder_ > 0);
 if (sent) stats_completion_event_consumed_ = false;
 return sent;
}

// Some DFPlayer firmware revisions ignore the first control command after a
// track finishes. RIOT-OS documents a volume query (0x43) as the workaround.
bool DFPlayerController::PrepareControlAfterPlaybackEndLocked() {
 uint16_t current_volume = 0;
 if (!QueryLocked(0x43, current_volume) || current_volume > 30) {
  ESP_LOGW(TAG, "post-playback recovery: volume query 0x43 failed/invalid; caller will apply bounded queue policy");
  return false;
 }
 ESP_LOGI(TAG, "post-playback recovery: volume query confirmed (%u); waiting 100 ms before next control command", current_volume);
 vTaskDelay(pdMS_TO_TICKS(100));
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
 player_reported_state_ = state; player_state_valid_ = true;
 if (state == 1) {
  playing = true;
  return false;
 }

 if (!QueryLocked(0x4E, count, static_cast<uint16_t>(folder), &folder_not_found)) return false;
 if (count > 0) folder_track_cache_[folder] = count;
 return true;
}
void DFPlayerController::ResetPlaybackSessionLocked() {
 // Start a new software playback session without sending a stop command.
 // The DFPlayer accepts a new track command directly; 0x42 may continue to
 // report the previous track as playing during a track switch.
 const int64_t now_ms=esp_timer_get_time()/1000;
 if(playback_seen_playing_||playback_segment_active_||monitor_paused_)
  NotifyPlaybackObserverLocked(PlaybackEventType::kStopped,now_ms);
 FreezePlaybackTimerLocked(now_ms);
 playback_monitor_active_=false;
 folder_sequence_active_=false;
 folder_sequence_state_=FolderSequenceState::kIdle;
 sequence_fault_=false;
 monitor_paused_=false;
 last_control_paused_=false;
 last_control_stopped_=false;
 playback_seen_playing_=false;
 playback_segment_active_=false;
 playback_confirmed_=false;
 player_reported_state_=-1;
 player_state_valid_=false;
 target_track_valid_=false;
 current_track_=0;
 current_folder_=-1;
 current_playback_stats_excluded_=next_playback_stats_excluded_.exchange(false);
  stats_completion_event_consumed_=false;
 folder_sequence_track_count_=0;
 folder_sequence_repeat_count_=1;folder_sequence_completed_rounds_=0;
 folder_sequence_tracks_.fill(DFPlayerTrackRef{});
 folder_sequence_completed_=0;
 folder_sequence_skipped_=0;
 folder_sequence_index_=0;
 folder_sequence_attempts_=0;
 folder_sequence_start_deadline_ms_=0;
 folder_stopped_confirmations_=0;busy_state_mismatch_samples_=0;busy_mismatch_recovery_attempted_=false;
 completed_play_count_=0;
 repeat_count_=1;
 playback_elapsed_ms_=0;
 playback_segment_start_ms_=0;
 consecutive_status_query_failures_=0;
 playback_finished_event_pending_=false;
 playback_finished_event_track_=0;
 ClearFolderSequenceEventsLocked();
 ESP_LOGI(TAG,"new playback session initialized without stop barrier");
}
bool DFPlayerController::SendFolderSequenceTrackAttemptLocked() {
 if(!folder_sequence_active_||folder_sequence_index_>=folder_sequence_track_count_)return false;
 if(folder_sequence_attempts_>=3){
  CompleteFolderSequenceTrackLocked("three start attempts exhausted",true);
  return false;
 }
 const DFPlayerTrackRef track_ref=folder_sequence_tracks_[folder_sequence_index_];
 const uint8_t track=track_ref.track;
 ++folder_sequence_attempts_;
 current_folder_=track_ref.folder;
 current_track_=track;
 const uint16_t parameter=static_cast<uint16_t>((static_cast<uint16_t>(current_folder_)<<8)|track);
 ESP_LOGI(TAG,"folder sequence start attempt %u/3: folder=%02d track=%03d index=%u/%u",
          folder_sequence_attempts_,current_folder_,track,static_cast<unsigned>(folder_sequence_index_+1),static_cast<unsigned>(folder_sequence_track_count_));
 if(!SendCommandLocked(0x0F,parameter,true)){
  ESP_LOGW(TAG,"folder sequence TX attempt %u/3 failed for track=%03u",
           folder_sequence_attempts_,track);
  folder_sequence_start_deadline_ms_=esp_timer_get_time()/1000+500;
  if(folder_sequence_attempts_>=3)CompleteFolderSequenceTrackLocked("three UART start transmissions failed",true);
  return false;
 }
 current_track_=track;target_track_valid_=true;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 playback_seen_playing_=false;playback_segment_active_=false;folder_stopped_confirmations_=0;busy_state_mismatch_samples_=0;
 folder_sequence_start_deadline_ms_=esp_timer_get_time()/1000+4000;
 folder_sequence_state_=FolderSequenceState::kActive;
 ESP_LOGI(TAG,"folder sequence command accepted: folder=%02d track=%03d; waiting for module playing report",
          current_folder_,current_track_);
 return true;
}
void DFPlayerController::CompleteFolderSequenceTrackLocked(const char* reason,bool skipped) {
 if(!folder_sequence_active_)return;
 const DFPlayerTrackRef completed_track=folder_sequence_tracks_[folder_sequence_index_];
 const int64_t completed_at_ms=esp_timer_get_time()/1000;
 if(!skipped&&!playback_seen_playing_&&!playback_segment_active_)
  NotifyPlaybackObserverLocked(PlaybackEventType::kStarted,completed_at_ms);
 NotifyPlaybackObserverLocked(skipped?PlaybackEventType::kStopped:PlaybackEventType::kCompleted,
                              completed_at_ms);
 ++folder_sequence_completed_;
 if(skipped)++folder_sequence_skipped_;
 ++folder_sequence_index_;
 busy_mismatch_recovery_attempted_=false;
 folder_sequence_attempts_=0;folder_sequence_start_deadline_ms_=0;
 playback_seen_playing_=false;playback_segment_active_=false;folder_stopped_confirmations_=0;
 playback_finished_event_pending_=false;playback_finished_event_track_=0;
 ESP_LOGI(TAG,"folder sequence track advanced (%s): finished/skipped=%u/%u previous=%02d/%03d round=%u/%u",
          reason?reason:"completion",static_cast<unsigned>(folder_sequence_completed_),
          static_cast<unsigned>(folder_sequence_track_count_)*folder_sequence_repeat_count_,
          completed_track.folder,completed_track.track,
          static_cast<unsigned>(folder_sequence_completed_rounds_+1),static_cast<unsigned>(folder_sequence_repeat_count_));
 if(folder_sequence_index_>=folder_sequence_track_count_){
  ++folder_sequence_completed_rounds_;
  if(folder_sequence_completed_rounds_>=folder_sequence_repeat_count_){
   folder_sequence_active_=false;playback_monitor_active_=false;
   folder_sequence_state_=FolderSequenceState::kCompleted;target_track_valid_=false;
   player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
   ESP_LOGI(TAG,"folder sequence COMPLETED: rounds=%u/%u tracks=%u skipped=%u",
            static_cast<unsigned>(folder_sequence_completed_rounds_),static_cast<unsigned>(folder_sequence_repeat_count_),
            static_cast<unsigned>(folder_sequence_completed_),static_cast<unsigned>(folder_sequence_skipped_));
   return;
  }
  folder_sequence_index_=0;
  ESP_LOGI(TAG,"folder sequence starting next complete round: %u/%u",
           static_cast<unsigned>(folder_sequence_completed_rounds_+1),static_cast<unsigned>(folder_sequence_repeat_count_));
 }
 // Some module revisions need a volume query before the next play command.
 // A failed workaround query is logged but must not terminate the user queue.
 if(!skipped&&!PrepareControlAfterPlaybackEndLocked())
  ESP_LOGW(TAG,"folder sequence continuing despite unavailable post-track 0x43 workaround query");
 SendFolderSequenceTrackAttemptLocked();
}
void DFPlayerController::DrainPlaybackEventsLocked() {
 if(playback_event_queue_==nullptr)return;
 uint16_t track=0;
 while(xQueueReceive(playback_event_queue_,&track,0)==pdTRUE){
  if(!folder_sequence_active_){
    if(playback_monitor_active_&&!monitor_paused_&&!last_control_stopped_&&
       current_folder_>0&&current_track_>0&&track==static_cast<uint16_t>(current_track_)&&
       !playback_seen_playing_&&!stats_completion_event_consumed_){
     const int64_t completed_at_ms=esp_timer_get_time()/1000;
     NotifyPlaybackObserverLocked(PlaybackEventType::kStarted,completed_at_ms);
     NotifyPlaybackObserverLocked(PlaybackEventType::kCompleted,completed_at_ms);
     stats_completion_event_consumed_=true;
    }else{
     ESP_LOGW(TAG,"0x3D event ignored: no matching active single track (event_track=%u)",track);
    }
    continue;
   }
  if(track!=0&&track!=static_cast<uint16_t>(current_track_)){ESP_LOGW(TAG,"0x3D event ignored: event track=%u does not match current folder=%02d track=%03d",track,current_folder_,current_track_);continue;}
  if(track!=0){
   uint16_t same_number_count=0;
   for(uint16_t i=0;i<folder_sequence_track_count_;++i)
    if(folder_sequence_tracks_[i].track==track)++same_number_count;
   if(same_number_count>1){
    ESP_LOGW(TAG,"0x3D event ignored: track number %u appears multiple times in the cross-folder queue; 0x42 stopped-state fallback will confirm completion",track);
    continue;
   }
  }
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
 const bool resume_sequence=folder_sequence_active_&&folder_sequence_track_count_>0&&folder_sequence_index_<folder_sequence_track_count_;
 const bool failed_sequence=sequence_fault_||folder_sequence_active_||folder_sequence_state_==FolderSequenceState::kStarting||folder_sequence_state_==FolderSequenceState::kActive||folder_sequence_state_==FolderSequenceState::kFault;
 const uint16_t saved_track_count=folder_sequence_track_count_;
 const uint16_t saved_index=folder_sequence_index_;
 const uint32_t saved_completed=folder_sequence_completed_;
 const uint32_t saved_skipped=folder_sequence_skipped_;
 const uint8_t saved_repeat_count=folder_sequence_repeat_count_;
 const uint8_t saved_completed_rounds=folder_sequence_completed_rounds_;
 ESP_LOGE(TAG,"DFPlayer recovery: resetting module%s",resume_sequence?"; current sequence will resume at the interrupted track":"; no automatic single-track resume");
 if(failed_sequence)folder_sequence_state_=FolderSequenceState::kRecovering;
 folder_sequence_active_=false;playback_monitor_active_=false;monitor_paused_=false;
 playback_confirmed_=false;player_state_valid_=false;player_reported_state_=-1;
 const int64_t recovery_at_ms=esp_timer_get_time()/1000;
 if(playback_segment_active_)NotifyPlaybackObserverLocked(PlaybackEventType::kPaused,recovery_at_ms);
 playback_seen_playing_=false;playback_segment_active_=false;folder_stopped_confirmations_=0;busy_state_mismatch_samples_=0;
 consecutive_status_query_failures_=0;ClearFolderSequenceEventsLocked();
 if(uart_response_queue_!=nullptr){UartResponse stale{};while(xQueueReceive(uart_response_queue_,&stale,0)==pdTRUE){}}
 FreezePlaybackTimerLocked(esp_timer_get_time()/1000);
 playback_elapsed_ms_=0;playback_segment_start_ms_=0;playback_segment_active_=false;
 completed_play_count_=0;repeat_count_=1;
 if(!resume_sequence){
  folder_sequence_track_count_=0;folder_sequence_completed_=0;folder_sequence_skipped_=0;folder_sequence_repeat_count_=1;folder_sequence_completed_rounds_=0;
  folder_sequence_tracks_.fill(DFPlayerTrackRef{});folder_sequence_index_=0;
 }
 folder_sequence_attempts_=0;folder_sequence_start_deadline_ms_=0;
 target_track_valid_=false;current_track_=0;current_folder_=-1;
 last_control_paused_=false;last_control_stopped_=false;
 auto fail=[&](const char* step){
  NotifyPlaybackObserverLocked(PlaybackEventType::kStopped,esp_timer_get_time()/1000);
  playback_monitor_active_=false;folder_sequence_active_=false;
  player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
  if(failed_sequence){folder_sequence_state_=FolderSequenceState::kFault;sequence_fault_=true;}
  last_status_="recovery_failed";last_confirmed_=false;
  ESP_LOGE(TAG,"DFPlayer recovery failed at %s; sequence cancelled",step);return false;
 };
 if(!SendCommandLocked(0x0C,0,false))return fail("reset TX");
 vTaskDelay(pdMS_TO_TICKS(1500));
 if(!SendCommandLocked(0x09,0x0002,false))return fail("TF select TX");
 vTaskDelay(pdMS_TO_TICKS(200));
 if(!SendCommandLocked(0x06,static_cast<uint16_t>(volume_),false))return fail("volume TX");
 vTaskDelay(pdMS_TO_TICKS(200));
 uint16_t file_count=0;
 if(!QueryLocked(0x48,file_count))return fail("TF verification query");
 last_device_count_=file_count;tf_card_present_=file_count>0;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 last_status_="recovered";last_confirmed_=true;
 if(resume_sequence&&file_count>0){
  folder_sequence_track_count_=saved_track_count;folder_sequence_index_=saved_index;
  folder_sequence_completed_=saved_completed;folder_sequence_skipped_=saved_skipped;
  folder_sequence_repeat_count_=saved_repeat_count;folder_sequence_completed_rounds_=saved_completed_rounds;
  folder_sequence_attempts_=0;folder_sequence_start_deadline_ms_=0;
  folder_sequence_active_=true;playback_monitor_active_=true;folder_sequence_state_=FolderSequenceState::kStarting;sequence_fault_=false;
  current_folder_=folder_sequence_tracks_[folder_sequence_index_].folder;
  current_track_=folder_sequence_tracks_[folder_sequence_index_].track;target_track_valid_=true;
  playback_seen_playing_=false;playback_segment_active_=false;folder_stopped_confirmations_=0;busy_state_mismatch_samples_=0;
  ESP_LOGW(TAG,"DFPlayer recovery verified by 0x48 (file_count=%u); resuming sequence at %02d/%03d index=%u/%u",
           file_count,current_folder_,current_track_,static_cast<unsigned>(folder_sequence_index_+1),static_cast<unsigned>(folder_sequence_track_count_));
  SendFolderSequenceTrackAttemptLocked();
 }else{
  folder_sequence_active_=false;playback_monitor_active_=false;
  folder_sequence_state_=failed_sequence?FolderSequenceState::kFault:FolderSequenceState::kIdle;
  sequence_fault_=failed_sequence;
  ESP_LOGW(TAG,"DFPlayer recovery verified by 0x48 (file_count=%u); sequence not resumed",file_count);
 }
 return true;
}
void DFPlayerController::MonitorPlayback() {
 std::unique_lock<std::timed_mutex> lock(mutex_,std::defer_lock);
 if(!lock.try_lock_for(std::chrono::milliseconds(20)))return;
 if(!playback_monitor_active_||!initialized_||sleeping_||monitor_paused_)return;
 const uint32_t invalid_now=rx_invalid_frames_.load();
 const uint32_t event_drops_now=rx_event_queue_drops_.load();
 const uint32_t response_drops_now=rx_response_queue_drops_.load();
 const bool rx_overflow=event_drops_now>last_seen_event_queue_drops_||response_drops_now>last_seen_response_queue_drops_;
 const bool repeated_bad_frames=invalid_now-last_seen_invalid_frames_>=3;
 last_seen_invalid_frames_=invalid_now;last_seen_event_queue_drops_=event_drops_now;last_seen_response_queue_drops_=response_drops_now;
 if(folder_sequence_active_&&(rx_overflow||repeated_bad_frames)){
  ESP_LOGW(TAG,"folder sequence continuing despite UART diagnostics: overflow=%s repeated_bad_frames=%s; 0x42 fallback remains active",
           rx_overflow?"true":"false",repeated_bad_frames?"true":"false");
 }
 uint16_t raw_state=0;
 const bool status_query_ok=QueryLocked(0x42,raw_state);
 DrainPlaybackEventsLocked();
 if(playback_finished_event_pending_){
  const uint16_t event_track=playback_finished_event_track_;
  ClearFolderSequenceEventsLocked();
  if(folder_sequence_active_&&event_track>0&&event_track==static_cast<uint16_t>(current_track_)){
   FreezePlaybackTimerLocked(esp_timer_get_time()/1000);
   CompleteFolderSequenceTrackLocked("matching 0x3D playback-finished event");
   return;
  }
 }
 if(!status_query_ok){
  player_state_valid_=false;
  if(folder_sequence_active_)folder_stopped_confirmations_=0;
  if(consecutive_status_query_failures_<255)++consecutive_status_query_failures_;
  ESP_LOGW(TAG,"playback monitor: 0x42 query failed (%u consecutive); keeping playback intact and continuing monitor",
           consecutive_status_query_failures_);
  // A status-query failure is a monitoring fault, not proof that playback
  // failed. Do not reset the DFPlayer or cancel the current track here.
  return;
 }
 const uint8_t device=static_cast<uint8_t>(raw_state>>8),state=static_cast<uint8_t>(raw_state&0xFF);
 if(device!=0x02||state>2){
  player_state_valid_=false;
  if(folder_sequence_active_)folder_stopped_confirmations_=0;
  if(consecutive_status_query_failures_<255)++consecutive_status_query_failures_;
  ESP_LOGW(TAG,"playback monitor: invalid 0x42 report=0x%04X (%u consecutive); keeping playback intact",
           raw_state,consecutive_status_query_failures_);
  // Invalid telemetry must not trigger a destructive module reset either.
  return;
 }
 consecutive_status_query_failures_=0;
 const int previous_reported_state=player_state_valid_?player_reported_state_:-1;
 player_reported_state_=state;player_state_valid_=true;
 static uint32_t monitor_samples=0;
 ++monitor_samples;
 if(previous_reported_state!=state||monitor_samples%5==0){
  ESP_LOGI(TAG,"playback monitor: valid 0x42 response=0x%04X state=%u BUSY=%d samples=%u",
           raw_state,state,busy_pin_configured_?gpio_get_level(kBusy):-1,
           static_cast<unsigned>(monitor_samples));
 }
 // No reliable evidence of audible output has been validated on this unit.
 playback_confirmed_=false;
 const int64_t now_ms=esp_timer_get_time()/1000;
 if(state==1){
  playback_seen_playing_=true; // module-reported, not acoustically confirmed
  if(!playback_segment_active_){
   playback_segment_active_=true;playback_segment_start_ms_=now_ms;
   if(!stats_completion_event_consumed_)
    NotifyPlaybackObserverLocked(PlaybackEventType::kStarted,now_ms);
  }
  if(folder_sequence_active_)folder_stopped_confirmations_=0;
  // 0x42 can remain stuck at "playing" after the hardware has become idle.
  // Require five consecutive 1-second samples with BUSY high before recovery;
  // BUSY remains corroborating evidence, never a track-completion signal.
  if(folder_sequence_active_&&busy_pin_configured_&&gpio_get_level(kBusy)==1){
   if(busy_state_mismatch_samples_<255)++busy_state_mismatch_samples_;
   if(busy_state_mismatch_samples_>=kBusyMismatchRecoverySamples){
    busy_state_mismatch_samples_=0;
    if(busy_mismatch_recovery_attempted_){
     ESP_LOGE(TAG,"DFPlayer state mismatch persisted after one module recovery; stopping this sequence to prevent repeated reset loops");
     FailFolderSequenceLocked("0x42 playing/BUSY inactive mismatch persisted after recovery");
     return;
    }
    busy_mismatch_recovery_attempted_=true;
    ESP_LOGE(TAG,"DFPlayer state mismatch: 0x42 reports playing while BUSY is inactive for %u consecutive samples; recovering module and resuming sequence at current track",
             static_cast<unsigned>(kBusyMismatchRecoverySamples));
    RecoverModuleLocked();
    return;
   }
  }else{
   busy_state_mismatch_samples_=0;
  }
  return;
 }
 if(state==2){
  if(folder_sequence_active_)folder_stopped_confirmations_=0;
  if(playback_segment_active_)NotifyPlaybackObserverLocked(PlaybackEventType::kPaused,now_ms);
  FreezePlaybackTimerLocked(now_ms);
  return;
 }
 if(folder_sequence_active_&&!playback_seen_playing_&&folder_sequence_start_deadline_ms_>0&&
    now_ms>=folder_sequence_start_deadline_ms_){
  ESP_LOGW(TAG,"folder sequence track=%03d has no playing report before start deadline; retrying",
           current_track_);
  SendFolderSequenceTrackAttemptLocked();
  return;
 }
 if(!playback_seen_playing_)return;
 FreezePlaybackTimerLocked(now_ms);
 if(folder_sequence_active_){
  if(folder_stopped_confirmations_<2)++folder_stopped_confirmations_;
  if(folder_stopped_confirmations_<2)return;
  CompleteFolderSequenceTrackLocked("two consecutive stopped 0x42 reports");
  return;
 }
 stats_completion_event_consumed_=true;
 NotifyPlaybackObserverLocked(PlaybackEventType::kCompleted,now_ms);
 if(completed_play_count_<repeat_count_)++completed_play_count_;
 if(completed_play_count_>=repeat_count_){playback_monitor_active_=false;player_reported_state_=0;player_state_valid_=true;return;}
 if(!PrepareControlAfterPlaybackEndLocked()){playback_monitor_active_=false;player_state_valid_=false;playback_confirmed_=false;return;}
 if(!ReplayCurrentTrackLocked()){playback_monitor_active_=false;player_state_valid_=false;playback_confirmed_=false;return;}
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;playback_seen_playing_=false;
}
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
   if(frame[3]==0x3D){
    const uint16_t track=static_cast<uint16_t>((static_cast<uint16_t>(frame[5])<<8)|frame[6]);++rx_event_frames_;
    if(playback_event_queue_==nullptr||xQueueSend(playback_event_queue_,&track,0)!=pdTRUE){
     ++rx_event_queue_drops_;ESP_LOGW(TAG,"RX 0x3D event queue full; dropped track=%u (total drops=%u)",track,(unsigned)rx_event_queue_drops_.load());
    }else{ESP_LOGW(TAG,"RX valid 0x3D PLAYBACK FINISHED event, track=%u",track);ESP_LOG_BUFFER_HEX(TAG,frame.data(),frame.size());}
   }else{
    UartResponse response{};std::copy(frame.begin(),frame.end(),response.frame.begin());response.received_at_us=esp_timer_get_time();
    if(uart_response_queue_==nullptr||xQueueSend(uart_response_queue_,&response,0)!=pdTRUE){
     ++rx_response_queue_drops_;ESP_LOGW(TAG,"UART response queue full; dropped command=0x%02X total drops=%u",frame[3],(unsigned)rx_response_queue_drops_.load());
    }
   }
   used=0;
  }
 }
}
bool DFPlayerController::QueryLocked(uint8_t cmd,uint16_t& value,uint16_t parameter,bool* folder_not_found) {
 if(uart_response_queue_==nullptr||uart_rx_task_==nullptr)return false;
 // DFPlayer replies have no transaction ID. Quarantine replies after timeout.
 if(query_quarantine_until_us_>esp_timer_get_time()){
  ESP_LOGW(TAG,"query 0x%02X waiting for late-response quarantine",cmd);
  while(esp_timer_get_time()<query_quarantine_until_us_){
   UartResponse discarded{};while(xQueueReceive(uart_response_queue_,&discarded,0)==pdTRUE){}
   vTaskDelay(pdMS_TO_TICKS(50));
  }
 }
 UartResponse stale{};unsigned stale_count=0;
 while(xQueueReceive(uart_response_queue_,&stale,0)==pdTRUE)++stale_count;
 if(stale_count)ESP_LOGW(TAG,"query 0x%02X discarded %u pre-transaction response(s)",cmd,stale_count);
 const int64_t sent_at_us=esp_timer_get_time();
 const uint8_t hi=static_cast<uint8_t>(parameter>>8),lo=static_cast<uint8_t>(parameter&0xFF);
 const uint16_t sum=static_cast<uint16_t>(0U-(kVersion+kLength+cmd+1+hi+lo));
 const std::array<uint8_t,10> expected_echo={kStart,kVersion,kLength,cmd,1,hi,lo,
  static_cast<uint8_t>(sum>>8),static_cast<uint8_t>(sum&0xFF),kEnd};
 if(!SendCommandLocked(cmd,parameter,true))return false;
 const int64_t deadline=sent_at_us+static_cast<int64_t>(kResponseMs)*1000;
 while(esp_timer_get_time()<deadline){
  const int64_t remaining=deadline-esp_timer_get_time();
  const TickType_t ticks=std::max<TickType_t>(1,pdMS_TO_TICKS(static_cast<uint32_t>((remaining+999)/1000)));
  UartResponse response{};if(xQueueReceive(uart_response_queue_,&response,ticks)!=pdTRUE)break;
  if(response.received_at_us<sent_at_us)continue;
  const auto& frame=response.frame;const uint8_t response_command=frame[3];
  if(std::equal(frame.begin(),frame.end(),expected_echo.begin())){
   ESP_LOGW(TAG,"query 0x%02X discarded exact TX echo",cmd);
   continue;
  }
  if(response_command==0x41)continue;
  const bool expected=response_command==cmd,folder_error=cmd==0x4E&&response_command==0x40;
  if(!expected&&!folder_error)continue;
  const uint16_t result=static_cast<uint16_t>((static_cast<uint16_t>(frame[5])<<8)|frame[6]);
  if(folder_error){if(result==0x0006&&folder_not_found)*folder_not_found=true;return false;}
  value=result;return true;
 }
 query_quarantine_until_us_=esp_timer_get_time()+1500000;
 ESP_LOGW(TAG,"query 0x%02X timed out; late-response quarantine=1500 ms",cmd);
 return false;
}

int DFPlayerController::CheckCardLocked(){
 // Use the last verified TF-card snapshot during ordinary playback/control.
 // Re-querying 0x48 before every play command adds unnecessary UART traffic
 // and can collide with playback monitoring on modules with fragile replies.
 if(last_device_count_>=0)return tf_card_present_?1:0;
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
 ResetPlaybackSessionLocked();
 if(!SendCommandLocked(0x03,t))return ResultLocked("failed",false,"播放命令发送失败","local_player_command_failed");
 current_track_=t;current_folder_=0;StartPlaybackTrackingLocked(repeat_count);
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
 ResetPlaybackSessionLocked();
 // Restore the validated folder-play transition: query volume, wait 100 ms,
 // then issue the new track command without requiring a stale 0x42 stop report.
 if(!PrepareControlAfterPlaybackEndLocked())
  return ResultLocked("timeout",false,"播放前音量查询失败，未发送文件夹播放命令","local_player_command_timeout");
 if(!SendCommandLocked(0x0F,parameter,true))return ResultLocked("failed",false,"文件夹播放命令发送失败","local_player_command_failed");
 current_folder_=folder;current_track_=track;StartPlaybackTrackingLocked(repeat_count);
 return ResultLocked("sent",false,"文件夹播放命令已发送；有限次数与播放时间按DFPlayer状态查询估算");
}
std::string DFPlayerController::PlayFolderSequence(uint8_t folder,const std::vector<uint8_t>& tracks,uint8_t repeat_count){
 std::vector<DFPlayerTrackRef> playlist;
 playlist.reserve(tracks.size());
 for(uint8_t track:tracks)playlist.push_back({folder,track});
 return PlaySequenceInternal(playlist,repeat_count,"play_folder_sequence");
}
std::string DFPlayerController::PlaySequence(const std::vector<DFPlayerTrackRef>& tracks,uint8_t repeat_count){
 return PlaySequenceInternal(tracks,repeat_count,"play_sequence");
}
std::string DFPlayerController::PlaySequenceInternal(const std::vector<DFPlayerTrackRef>& tracks,uint8_t repeat_count,const char* command_name){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\",\"message\":\"本地播放器正忙\"}";
 last_command_=(command_name!=nullptr?command_name:"play_sequence");
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(tracks.empty()||tracks.size()>kMaxSequenceTracks)
  return ResultLocked("rejected",false,"播放队列必须指定1到2048首曲目","local_player_command_rejected");
 if(repeat_count<1||repeat_count>99)
  return ResultLocked("rejected",false,"整组重复次数必须为1到99","local_player_command_rejected");
 for(const auto& track:tracks){
  if(track.folder<1||track.folder>99||track.track<1)
   return ResultLocked("rejected",false,"每首曲目必须提供有效目录编号01-99和曲目编号001-255","local_player_command_rejected");
 }
 const int card=CheckCardLocked();
 if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");
 if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 // Reuse the established sequence state machine, including the validated
 // volume-query transition, completion detection, bounded retries and repeats.
 ResetPlaybackSessionLocked();
 if(!PrepareControlAfterPlaybackEndLocked())
  return ResultLocked("timeout",false,"顺序播放启动前音量查询失败，未发送播放命令","local_player_command_timeout");
 ClearFolderSequenceEventsLocked();
 folder_sequence_tracks_.fill(DFPlayerTrackRef{});
 std::copy(tracks.begin(),tracks.end(),folder_sequence_tracks_.begin());
 folder_sequence_track_count_=static_cast<uint16_t>(tracks.size());
 folder_sequence_completed_=0;folder_sequence_skipped_=0;folder_sequence_index_=0;folder_sequence_attempts_=0;
 folder_sequence_repeat_count_=repeat_count;folder_sequence_completed_rounds_=0;
 folder_sequence_start_deadline_ms_=0;folder_sequence_active_=true;
 folder_sequence_state_=FolderSequenceState::kStarting;sequence_fault_=false;
 current_folder_=tracks.front().folder;current_track_=tracks.front().track;target_track_valid_=true;
 repeat_count_=1;completed_play_count_=0;playback_elapsed_ms_=0;playback_segment_start_ms_=0;
 playback_segment_active_=false;playback_seen_playing_=false;playback_monitor_active_=true;
 monitor_paused_=false;last_control_paused_=false;last_control_stopped_=false;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 folder_stopped_confirmations_=0;consecutive_status_query_failures_=0;
 SendFolderSequenceTrackAttemptLocked();
 char message[256];
 if(command_name!=nullptr&&std::strcmp(command_name,"play_folder_sequence")==0){
  std::snprintf(message,sizeof(message),"已接受目录%02u的%u首指定曲目，整组播放%u轮",
                static_cast<unsigned>(tracks.front().folder),static_cast<unsigned>(tracks.size()),static_cast<unsigned>(repeat_count));
 }else{
  std::snprintf(message,sizeof(message),"已接受%u首指定曲目，整组播放%u轮（支持跨目录）",
                static_cast<unsigned>(tracks.size()),static_cast<unsigned>(repeat_count));
 }
 return ResultLocked("sent",false,message);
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
 player_reported_state_=player_state;player_state_valid_=true;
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
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");
 if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 uint16_t raw_state=0;
 if(!QueryLocked(0x42,raw_state))return ResultLocked("timeout",false,"无法读取DFPlayer播放状态","local_player_command_timeout");
 const uint8_t device=static_cast<uint8_t>(raw_state>>8),state=static_cast<uint8_t>(raw_state&0xFF);
 if(device!=0x02||state>2)return ResultLocked("error",false,"DFPlayer返回了无法识别的设备或播放状态","local_player_command_failed");
 player_reported_state_=state;player_state_valid_=true;
 if(state==1){
  last_command_="pause";
  if(!SendCommandLocked(0x0E,0))return ResultLocked("failed",false,"暂停命令发送失败","local_player_command_failed");
  const int64_t pause_at_ms=esp_timer_get_time()/1000;
  if(playback_segment_active_)NotifyPlaybackObserverLocked(PlaybackEventType::kPaused,pause_at_ms);
  FreezePlaybackTimerLocked(pause_at_ms);
  monitor_paused_=true;last_control_paused_=true;last_control_stopped_=false;
  player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
  return ResultLocked("sent",false,"暂停命令已发送，播放状态待重新读取");
 }
 if(state==2){
  last_command_="resume";
  if(!SendCommandLocked(0x0D,0))return ResultLocked("failed",false,"继续命令发送失败","local_player_command_failed");
  monitor_paused_=false;last_control_paused_=false;last_control_stopped_=false;
  player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
  return ResultLocked("sent",false,"继续命令已发送，播放状态待重新读取");
 }
 if(target_track_valid_&&current_track_>0){
  last_command_="play";
  const uint8_t command=current_folder_>0?0x0F:0x03;
  const uint16_t parameter=current_folder_>0?static_cast<uint16_t>((current_folder_<<8)|current_track_):static_cast<uint16_t>(current_track_);
  if(!SendCommandLocked(command,parameter))return ResultLocked("failed",false,"重新播放命令发送失败","local_player_command_failed");
  StartPlaybackTrackingLocked(1);
  return ResultLocked("sent",false,"已从上次曲目重新开始播放");
 }
 return ResultLocked("error",false,"播放器当前已停止，没有可继续的上一首曲目","local_player_nothing_to_resume");
}
std::string DFPlayerController::Pause(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="pause";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(!SendCommandLocked(0x0E,0))return ResultLocked("failed",false,"暂停命令发送失败","local_player_command_failed");
 const int64_t pause_at_ms=esp_timer_get_time()/1000;
 if(playback_segment_active_)NotifyPlaybackObserverLocked(PlaybackEventType::kPaused,pause_at_ms);
 FreezePlaybackTimerLocked(pause_at_ms);
 monitor_paused_=true;last_control_paused_=true;last_control_stopped_=false;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 return ResultLocked("sent",false,"暂停命令已发送，播放状态待重新读取");
}
std::string DFPlayerController::PauseIfPlaying(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 uint16_t raw_state=0;
 if(!QueryLocked(0x42,raw_state))return ResultLocked("timeout",false,"无法读取DFPlayer播放状态，未发送暂停命令","local_player_command_timeout");
 const uint8_t device=static_cast<uint8_t>(raw_state>>8),state=static_cast<uint8_t>(raw_state&0xFF);
 if(device!=0x02||state>2)return ResultLocked("error",false,"DFPlayer返回了无法识别的设备或播放状态，未发送暂停命令","local_player_command_failed");
 player_reported_state_=state;player_state_valid_=true;
 if(state!=1)return ResultLocked("unchanged",true,"DFPlayer当前未报告正在播放，未发送暂停命令");
 last_command_="pause";
 if(!SendCommandLocked(0x0E,0))return ResultLocked("failed",false,"暂停命令发送失败","local_player_command_failed");
 const int64_t pause_at_ms=esp_timer_get_time()/1000;
 if(playback_segment_active_)NotifyPlaybackObserverLocked(PlaybackEventType::kPaused,pause_at_ms);
 FreezePlaybackTimerLocked(pause_at_ms);
 monitor_paused_=true;last_control_paused_=true;last_control_stopped_=false;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 return ResultLocked("sent",false,"DFPlayer报告正在播放，暂停命令已发送，状态待重新读取");
}

std::string DFPlayerController::Resume(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="resume";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 int card=CheckCardLocked();if(card<0)return ResultLocked("timeout",false,"无法确认TF卡状态","local_player_command_timeout");
 if(card==0)return ResultLocked("error",false,"DFPlayer未检测到TF卡","local_player_no_tf_card");
 if(!last_control_stopped_&&!last_control_paused_&&!target_track_valid_)
  return ResultLocked("error",false,"当前没有可继续的曲目；请先选择曲目播放","local_player_nothing_to_resume");
 const bool restart=target_track_valid_&&current_track_>0&&
     (last_control_stopped_||(!folder_sequence_active_&&!last_control_paused_&&player_state_valid_&&player_reported_state_==0));
 const uint8_t command=restart?(current_folder_>0?0x0F:0x03):0x0D;
 const uint16_t parameter=restart?(current_folder_>0?static_cast<uint16_t>((current_folder_<<8)|current_track_):static_cast<uint16_t>(current_track_)):0;
 if(!SendCommandLocked(command,parameter))return ResultLocked("failed",false,"继续播放命令发送失败","local_player_command_failed");
 if(restart)StartPlaybackTrackingLocked(1);
 monitor_paused_=false;last_control_paused_=false;last_control_stopped_=false;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 return ResultLocked("sent",false,restart?"已从上次曲目重新开始播放":"继续播放命令已发送，播放状态待重新读取");
}
std::string DFPlayerController::Stop(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="stop";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(!SendCommandLocked(0x16,0))return ResultLocked("failed",false,"停止命令发送失败","local_player_command_failed");
 const int64_t stop_at_ms=esp_timer_get_time()/1000;
 NotifyPlaybackObserverLocked(PlaybackEventType::kStopped,stop_at_ms);
 FreezePlaybackTimerLocked(stop_at_ms);
 playback_monitor_active_=false;monitor_paused_=false;last_control_paused_=false;last_control_stopped_=true;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 folder_sequence_active_=false;folder_sequence_state_=FolderSequenceState::kIdle;sequence_fault_=false;
 folder_sequence_track_count_=0;folder_sequence_completed_=0;folder_sequence_skipped_=0;folder_sequence_repeat_count_=1;folder_sequence_completed_rounds_=0;folder_sequence_tracks_.fill(DFPlayerTrackRef{});
 folder_sequence_index_=0;folder_sequence_attempts_=0;folder_sequence_start_deadline_ms_=0;folder_stopped_confirmations_=0;
 playback_seen_playing_=false;ClearFolderSequenceEventsLocked();
 return ResultLocked("sent",false,"停止命令已发送，保留上一首曲目供再次继续");
}
std::string DFPlayerController::Next(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="next";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 int next_track=0;
 if(current_folder_>0){
  uint16_t folder_count=0;bool playing=false,folder_not_found=false;
  if(!EnsureFolderTrackCountLocked(static_cast<uint8_t>(current_folder_),folder_count,playing,folder_not_found)){
   if(playing)return ResultLocked("error",false,"当前目录曲目数量尚未缓存且播放器正在播放；未发送0x4E","track_count_not_cached_while_playing");
   if(folder_not_found)return ResultLocked("not_found",true,"当前文件夹不存在","local_player_folder_not_found");
   return ResultLocked("timeout",false,"无法安全取得当前文件夹曲目数量","local_player_command_timeout");
  }
  if(folder_count==0)return ResultLocked("error",true,"当前文件夹没有可播放曲目","local_player_empty_folder");
  next_track=current_track_>0?current_track_%folder_count+1:1;
  const uint16_t parameter=static_cast<uint16_t>((current_folder_<<8)|next_track);
  if(!SendCommandLocked(0x0F,parameter,true))return ResultLocked("failed",false,"文件夹下一首播放命令发送失败","local_player_command_failed");
 }else{
  if(!SendCommandLocked(0x01,0))return ResultLocked("failed",false,"下一首命令发送失败","local_player_command_failed");
  if(current_track_>0&&last_device_count_>0)next_track=current_track_%last_device_count_+1;
 }
 if(next_track>0){current_track_=next_track;target_track_valid_=true;}else target_track_valid_=false;
 StartPlaybackTrackingLocked(1);
 if(next_track==0)target_track_valid_=false;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 return ResultLocked("sent",false,"下一首播放命令已发送；曲目身份待确认");
}
std::string DFPlayerController::Previous(){
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="previous";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 int previous_track=0;
 if(current_folder_>0){
  uint16_t folder_count=0;bool playing=false,folder_not_found=false;
  if(!EnsureFolderTrackCountLocked(static_cast<uint8_t>(current_folder_),folder_count,playing,folder_not_found)){
   if(playing)return ResultLocked("error",false,"当前目录曲目数量尚未缓存且播放器正在播放；未发送0x4E","track_count_not_cached_while_playing");
   if(folder_not_found)return ResultLocked("not_found",true,"当前文件夹不存在","local_player_folder_not_found");
   return ResultLocked("timeout",false,"无法安全取得当前文件夹曲目数量","local_player_command_timeout");
  }
  if(folder_count==0)return ResultLocked("error",true,"当前文件夹没有可播放曲目","local_player_empty_folder");
  previous_track=current_track_>1?current_track_-1:folder_count;
  const uint16_t parameter=static_cast<uint16_t>((current_folder_<<8)|previous_track);
  if(!SendCommandLocked(0x0F,parameter,true))return ResultLocked("failed",false,"文件夹上一首播放命令发送失败","local_player_command_failed");
 }else{
  if(!SendCommandLocked(0x02,0))return ResultLocked("failed",false,"上一首命令发送失败","local_player_command_failed");
  if(current_track_>1)previous_track=current_track_-1;
  else if(last_device_count_>0)previous_track=last_device_count_;
 }
 if(previous_track>0){current_track_=previous_track;target_track_valid_=true;}else target_track_valid_=false;
 StartPlaybackTrackingLocked(1);
 if(previous_track==0)target_track_valid_=false;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 return ResultLocked("sent",false,"上一首播放命令已发送；曲目身份待确认");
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
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 last_command_="sleep";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 if(!SendCommandLocked(0x16,0))return ResultLocked("failed",false,"休眠前停止播放命令发送失败","local_player_command_failed");
 const int64_t stop_at_ms=esp_timer_get_time()/1000;
 NotifyPlaybackObserverLocked(PlaybackEventType::kStopped,stop_at_ms);
 FreezePlaybackTimerLocked(stop_at_ms);
 playback_monitor_active_=false;monitor_paused_=false;last_control_paused_=false;last_control_stopped_=true;
 player_reported_state_=-1;player_state_valid_=false;playback_confirmed_=false;
 folder_sequence_active_=false;folder_sequence_state_=FolderSequenceState::kIdle;sequence_fault_=false;
 folder_sequence_track_count_=0;folder_sequence_completed_=0;folder_sequence_skipped_=0;folder_sequence_repeat_count_=1;folder_sequence_completed_rounds_=0;folder_sequence_tracks_.fill(DFPlayerTrackRef{});
 folder_sequence_index_=0;folder_sequence_attempts_=0;folder_sequence_start_deadline_ms_=0;folder_stopped_confirmations_=0;
 playback_seen_playing_=false;ClearFolderSequenceEventsLocked();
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
 std::unique_lock<std::timed_mutex> l(mutex_,std::defer_lock);
 if(!l.try_lock_for(std::chrono::milliseconds(kLockMs)))
  return "{\"status\":\"failed\",\"confirmed\":false,\"code\":\"local_player_command_failed\"}";
 if(!ReadyLocked())return ResultLocked("error",false,"本地播放器尚未初始化","local_player_not_ready");
 const int busy=busy_pin_configured_?gpio_get_level(kBusy):-1;
 const bool card_valid=last_device_count_>=0;
 const int file_count=card_valid?last_device_count_:0;
 const int state=player_state_valid_?player_reported_state_:-1;
 const char* reported=state==0?"stopped":(state==1?"playing":(state==2?"paused":"unknown"));
 const char* label=state==0?"stopped_reported":(state==1?"playing_unverified":(state==2?"paused_unverified":"unknown"));
 const int64_t now_ms=esp_timer_get_time()/1000;
 const int64_t elapsed_ms=playback_elapsed_ms_+(playback_segment_active_?std::max<int64_t>(0,now_ms-playback_segment_start_ms_):0);
 const int remaining=std::max<int>(0,static_cast<int>(repeat_count_)-static_cast<int>(completed_play_count_));
 const int current_repeat=(state==1||state==2)?std::min<int>(repeat_count_,completed_play_count_+1):completed_play_count_;
 static char b[1600];  // Mutex-serialized; keep the JSON buffer off the task stack.
 std::snprintf(b,sizeof(b),
  "{\"status\":\"observed\",\"confirmed\":false,\"initialized\":true,\"tf_card_status_valid\":%s,\"tf_card_present\":%s,\"tf_file_count\":%d,\"player_state\":%d,\"player_state_label\":\"%s\",\"player_reported_state\":\"%s\",\"player_state_valid\":%s,\"module_reports_playing\":%s,\"playback_confirmed\":false,\"playback_confirmation\":\"unknown\",\"is_playing\":null,\"sequence_state\":\"%s\",\"sequence_fault\":%s,\"current_folder\":%d,\"target_track\":%d,\"target_track_valid\":%s,\"track_identity_confirmed\":false,\"current_folder_track\":%d,\"current_tf_track_index\":0,\"folder_sequence_active\":%s,\"folder_sequence_track_count\":%u,\"folder_sequence_completed\":%u,\"folder_sequence_skipped\":%u,\"folder_sequence_repeat_count\":%u,\"folder_sequence_completed_rounds\":%u,\"folder_sequence_index\":%u,\"folder_sequence_attempts\":%u,\"busy_state\":\"%s\",\"playback_elapsed_seconds_estimate\":%lld,\"repeat_count\":%u,\"completed_play_count\":%u,\"current_repeat_index\":%d,\"remaining_play_count\":%d,\"progress_is_estimate\":true,\"volume\":%d,\"last_command\":\"status\",\"status_source\":\"cached_snapshot_no_uart_query\"}",
  card_valid?"true":"false",card_valid?(tf_card_present_?"true":"false"):"null",file_count,
  state, label, reported, player_state_valid_?"true":"false",state==1?"true":"false",
  FolderSequenceStateNameLocked(),sequence_fault_?"true":"false",
  current_folder_,current_track_,target_track_valid_?"true":"false",current_folder_>0?current_track_:0,
  folder_sequence_active_?"true":"false",static_cast<unsigned>(folder_sequence_track_count_),static_cast<unsigned>(folder_sequence_completed_),static_cast<unsigned>(folder_sequence_skipped_),static_cast<unsigned>(folder_sequence_repeat_count_),static_cast<unsigned>(folder_sequence_completed_rounds_),static_cast<unsigned>(folder_sequence_index_),static_cast<unsigned>(folder_sequence_attempts_),BusyStateName(busy),
  static_cast<long long>(elapsed_ms/1000),repeat_count_,completed_play_count_,current_repeat,remaining,volume_);
 return b;
}
