#include <Arduino.h>
#include <FS.h>
#include <SPIFFS.h>
#include <TFT_eSPI.h>
#include <SD.h>
#include <SPI.h>
#include <lvgl.h>
#include "AudioFileSourceSD.h"
#include "AudioFileSourceBuffer.h"
#include "AudioFileSourceID3.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputBuffer.h"
#include "AudioOutputI2S.h"

static const uint8_t TFT_BL_PIN = 27;
static const uint8_t BUZZER_PIN = 26;
static const uint8_t BUZZER_CH = 0;

static const uint8_t SD_CS_PIN = 5;
static const uint8_t SD_SCK_PIN = 18;
static const uint8_t SD_MISO_PIN = 19;
static const uint8_t SD_MOSI_PIN = 23;
static const uint32_t SD_SPI_FREQ_FAST = 20000000;
static const uint32_t SD_SPI_FREQ_SAFE = 8000000;
static const uint16_t TOUCH_Z_THRESHOLD = 120;
static const char *HINT_TEXT = "Tap to select, double-tap to play";

static const char *CALIBRATION_FILE = "/TouchCalData1";
static const bool REPEAT_CAL = false;

static const uint16_t SCREEN_W = 240;
static const uint16_t SCREEN_H = 320;
static const uint16_t HEADER_H = 34;
static const uint16_t LIST_TOP = 34;
static const uint16_t LIST_HEIGHT = 196;
static const uint16_t CONTROLS_TOP = 230;
static const uint16_t CONTROLS_H = 52;
static const uint16_t PROGRESS_TOP = 282;
static const uint16_t PROGRESS_H = 38;

static const int MAX_SONGS = 64;
static const int AUDIO_SOURCE_BUFFER_BYTES = 32768;
static const int AUDIO_OUTPUT_BUFFER_SAMPLES = 8192;
static const int AUDIO_I2S_DMA_BUFFERS = 16;

TFT_eSPI tft;
SPIClass sdspi(HSPI);

static lv_disp_draw_buf_t draw_buf;
static lv_color_t *buf1 = nullptr;
static lv_color_t *buf2 = nullptr;
static lv_color_t fallback_buf[SCREEN_W * 40];

static lv_obj_t *song_list = nullptr;
static lv_obj_t *title_label = nullptr;
static lv_obj_t *count_label = nullptr;
static lv_obj_t *status_label = nullptr;
static lv_obj_t *progress_bar = nullptr;
static lv_obj_t *progress_label = nullptr;
static lv_obj_t *play_btn_label = nullptr;
static lv_obj_t *volume_label = nullptr;
static lv_obj_t *song_buttons[MAX_SONGS] = {nullptr};
static lv_style_t style_song_checked;

static String songs[MAX_SONGS];
static int song_count = 0;
static int selected_idx = -1;
static bool is_playing = false;
static uint32_t track_started_ms = 0;
static uint32_t track_duration_ms = 180000;
static int last_short_click_idx = -1;
static uint32_t last_short_click_ms = 0;
static uint32_t last_play_start_ms = 0;
static float audio_gain = 0.35f;

static bool touch_debug_log = false;

static AudioGeneratorMP3 *mp3 = nullptr;
static AudioFileSourceSD *audio_file = nullptr;
static AudioFileSourceBuffer *audio_buf = nullptr;
static AudioFileSourceID3 *audio_id3 = nullptr;
static AudioOutputI2S *audio_i2s = nullptr;
static AudioOutputBuffer *audio_out_buf = nullptr;
static AudioOutput *audio_out = nullptr;

// Known-good calibration from factory sample for this panel revision.
static const uint16_t DEFAULT_TOUCH_CAL[5] = {472, 3300, 386, 3392, 3};

static String short_name(const String &path)
{
  int slash = path.lastIndexOf('/');
  if (slash < 0 || slash >= path.length() - 1) return path;
  return path.substring(slash + 1);
}

static bool init_sd()
{
  pinMode(SD_CS_PIN, OUTPUT);
  digitalWrite(SD_CS_PIN, HIGH);
  sdspi.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN);
  sdspi.setFrequency(SD_SPI_FREQ_FAST);
  Serial.println("SD SPI host: HSPI");

  if (SD.begin(SD_CS_PIN, sdspi)) {
    Serial.printf("SD init at %lu Hz\n", (unsigned long)SD_SPI_FREQ_FAST);
    return true;
  }

  Serial.printf("SD init failed at %lu Hz, retry at %lu Hz\n",
                (unsigned long)SD_SPI_FREQ_FAST,
                (unsigned long)SD_SPI_FREQ_SAFE);
  SD.end();
  sdspi.setFrequency(SD_SPI_FREQ_SAFE);
  return SD.begin(SD_CS_PIN, sdspi);
}

static void collect_mp3_files(File dir, const String &base)
{
  while (true) {
    File entry = dir.openNextFile();
    if (!entry) break;

    String name = String(entry.name());
    String full = (base == "/") ? ("/" + name) : (base + "/" + name);

    if (entry.isDirectory()) {
      collect_mp3_files(entry, full);
    } else {
      String low = full;
      low.toLowerCase();
      if (low.endsWith(".mp3") && song_count < MAX_SONGS) {
        songs[song_count++] = full;
      }
    }

    entry.close();
  }
}

static void update_header()
{
  lv_label_set_text(title_label, "LVGL Music Player");
  lv_label_set_text_fmt(count_label, "%d files", song_count);
}

static void update_status(const String &msg)
{
  lv_label_set_text(status_label, msg.c_str());
}

static void update_play_button()
{
  lv_label_set_text(play_btn_label, is_playing ? "Stop" : "Play");
}

static void update_volume_label()
{
  if (volume_label) {
    lv_label_set_text_fmt(volume_label, "Vol %d%%", (int)(audio_gain * 100.0f + 0.5f));
  }
}

static void update_progress_ui()
{
  uint32_t elapsed = is_playing ? (millis() - track_started_ms) : 0;
  if (elapsed > track_duration_ms) elapsed = track_duration_ms;

  int progress = 0;
  if (track_duration_ms > 0) {
    progress = (int)((uint64_t)elapsed * 1000 / track_duration_ms);
  }

  lv_bar_set_value(progress_bar, progress, LV_ANIM_OFF);

  uint32_t cur_s = elapsed / 1000;
  uint32_t dur_s = track_duration_ms / 1000;
  lv_label_set_text_fmt(progress_label, "%02lu:%02lu / %02lu:%02lu",
                        cur_s / 60, cur_s % 60, dur_s / 60, dur_s % 60);
}

static void stop_playback();

static void audio_cleanup()
{
  if (mp3) {
    delete mp3;
    mp3 = nullptr;
  }
  if (audio_id3) {
    delete audio_id3;
    audio_id3 = nullptr;
  }
  if (audio_buf) {
    delete audio_buf;
    audio_buf = nullptr;
  }
  if (audio_file) {
    if (audio_file->isOpen()) {
      audio_file->close();
    }
    delete audio_file;
    audio_file = nullptr;
  }
}

static void audio_release_output()
{
  if (audio_out_buf) {
    delete audio_out_buf;
    audio_out_buf = nullptr;
  }
  if (audio_i2s) {
    audio_i2s->stop();
    delete audio_i2s;
    audio_i2s = nullptr;
  }
  audio_out = nullptr;
}

static bool audio_prepare_chain(const String &path)
{
  File probe = SD.open(path.c_str(), FILE_READ);
  if (!probe) {
    Serial.printf("[AUDIO] SD open failed: %s\n", path.c_str());
    return false;
  }
  size_t probe_size = probe.size();
  probe.close();

  audio_file = new AudioFileSourceSD(path.c_str());
  if (!audio_file) {
    Serial.println("[AUDIO] alloc AudioFileSourceSD failed");
    return false;
  }
  if (!audio_file->isOpen()) {
    Serial.printf("[AUDIO] file source not open: %s\n", path.c_str());
    return false;
  }

  audio_buf = new AudioFileSourceBuffer(audio_file, AUDIO_SOURCE_BUFFER_BYTES);
  if (!audio_buf) {
    Serial.println("[AUDIO] alloc AudioFileSourceBuffer failed");
    return false;
  }

  audio_id3 = new AudioFileSourceID3(audio_buf);
  if (!audio_id3) {
    Serial.println("[AUDIO] alloc AudioFileSourceID3 failed");
    return false;
  }

  mp3 = new AudioGeneratorMP3();
  if (!mp3) {
    Serial.println("[AUDIO] alloc AudioGeneratorMP3 failed");
    return false;
  }

  Serial.printf("[AUDIO] chain ready, size=%u bytes, heap=%u\n",
                (unsigned)probe_size, (unsigned)ESP.getFreeHeap());

  return true;
}

static bool audio_ensure_output(int apll_mode)
{
  if (audio_out) return true;

  audio_i2s = new AudioOutputI2S(0, AudioOutputI2S::INTERNAL_DAC, AUDIO_I2S_DMA_BUFFERS, apll_mode);
  if (!audio_i2s) {
    Serial.println("[AUDIO] alloc AudioOutputI2S failed");
    return false;
  }
  audio_i2s->SetOutputModeMono(true);
  audio_i2s->SetGain(audio_gain);

  audio_out_buf = new AudioOutputBuffer(AUDIO_OUTPUT_BUFFER_SAMPLES, audio_i2s);
  if (!audio_out_buf) {
    Serial.println("[AUDIO] alloc AudioOutputBuffer failed");
    audio_release_output();
    return false;
  }
  audio_out = audio_out_buf;

  Serial.printf("[AUDIO] output created, apll=%d dma=%d outBuf=%d srcBuf=%d heap=%u\n",
                apll_mode,
                AUDIO_I2S_DMA_BUFFERS,
                AUDIO_OUTPUT_BUFFER_SAMPLES,
                AUDIO_SOURCE_BUFFER_BYTES,
                (unsigned)ESP.getFreeHeap());

  return true;
}

static bool audio_start(const String &path)
{
  Serial.printf("[AUDIO] start: %s (heap=%u)\n", path.c_str(), (unsigned)ESP.getFreeHeap());
  audio_cleanup();

  if (!audio_ensure_output(AudioOutputI2S::APLL_AUTO)) {
    Serial.println("[AUDIO] ensure output failed (APLL_AUTO)");
    return false;
  }

  if (!audio_prepare_chain(path)) {
    audio_cleanup();
    Serial.println("[AUDIO] prepare chain failed");
    return false;
  }

  if (!mp3->begin(audio_id3, audio_out)) {
    audio_cleanup();
    Serial.println("[AUDIO] mp3->begin failed (attempt 1)");

    // Recover from occasional I2S registration failure by recreating output once.
    audio_release_output();
    delay(20);

    if (!audio_ensure_output(AudioOutputI2S::APLL_DISABLE)) {
      Serial.println("[AUDIO] ensure output failed (APLL_DISABLE)");
      return false;
    }
    if (!audio_prepare_chain(path)) {
      audio_cleanup();
      Serial.println("[AUDIO] prepare chain failed (attempt 2)");
      return false;
    }
    if (!mp3->begin(audio_id3, audio_out)) {
      audio_cleanup();
      Serial.println("[AUDIO] mp3->begin failed (attempt 2)");
      return false;
    }
  }

  Serial.println("[AUDIO] begin ok");

  return true;
}

static void start_play_selected()
{
  if (selected_idx < 0 || selected_idx >= song_count) return;

  uint32_t now = millis();
  if ((now - last_play_start_ms) < 250) return;
  last_play_start_ms = now;

  if (!audio_start(songs[selected_idx])) {
    is_playing = false;
    update_play_button();
    update_status(String("Play failed: ") + short_name(songs[selected_idx]));
    Serial.print("Play failed: ");
    Serial.println(songs[selected_idx]);
    return;
  }

  is_playing = true;
  track_started_ms = millis();
  update_play_button();
  update_status(String("Playing: ") + short_name(songs[selected_idx]));
  update_progress_ui();

  Serial.print("Play selected: ");
  Serial.println(songs[selected_idx]);
}

static void stop_playback()
{
  audio_cleanup();
  is_playing = false;
  update_play_button();
  update_status("Stopped");
  update_progress_ui();
}

static void select_song(int idx)
{
  if (idx < 0 || idx >= song_count) return;

  if (selected_idx >= 0 && selected_idx < song_count && song_buttons[selected_idx]) {
    lv_obj_clear_state(song_buttons[selected_idx], LV_STATE_CHECKED);
  }

  selected_idx = idx;

  if (song_buttons[selected_idx]) {
    lv_obj_add_state(song_buttons[selected_idx], LV_STATE_CHECKED);
    lv_obj_scroll_to_view(song_buttons[selected_idx], LV_ANIM_ON);
  }

  update_status(String("Selected: ") + short_name(songs[selected_idx]));
}

static void move_selection(int delta)
{
  if (song_count == 0) return;

  int idx = selected_idx;
  if (idx < 0) idx = 0;
  idx += delta;
  if (idx < 0) idx = song_count - 1;
  if (idx >= song_count) idx = 0;
  select_song(idx);

  if (is_playing) {
    start_play_selected();
  }
}

static void song_item_event_cb(lv_event_t *e)
{
  int idx = (int)(uintptr_t)lv_event_get_user_data(e);
  lv_event_code_t code = lv_event_get_code(e);

  // Resistive touch jitter often cancels CLICK/RELEASED; act on PRESSED.
  if (code == LV_EVENT_PRESSED) {
    if (touch_debug_log) {
      Serial.printf("song_item_event: idx=%d\n", idx);
    }
    uint32_t now = millis();
    if (idx == last_short_click_idx && (now - last_short_click_ms) < 350) {
      select_song(idx);
      start_play_selected();
      last_short_click_idx = -1;
      last_short_click_ms = 0;
    } else {
      select_song(idx);
      last_short_click_idx = idx;
      last_short_click_ms = now;
    }
  }
}

static void prev_btn_event_cb(lv_event_t *e)
{
  if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
    if (touch_debug_log) Serial.println("prev_btn_event");
    move_selection(-1);
  }
}

static void play_btn_event_cb(lv_event_t *e)
{
  if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
    if (touch_debug_log) Serial.println("play_btn_event");
    if (is_playing) stop_playback();
    else start_play_selected();
  }
}

static void next_btn_event_cb(lv_event_t *e)
{
  if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
    if (touch_debug_log) Serial.println("next_btn_event");
    move_selection(1);
  }
}

static void vol_down_btn_event_cb(lv_event_t *e)
{
  if (lv_event_get_code(e) != LV_EVENT_PRESSED) return;
  audio_gain -= 0.05f;
  if (audio_gain < 0.0f) audio_gain = 0.0f;
  if (audio_i2s) audio_i2s->SetGain(audio_gain);
  update_volume_label();
  update_status(String("Volume: ") + (int)(audio_gain * 100.0f + 0.5f) + "%");
}

static void vol_up_btn_event_cb(lv_event_t *e)
{
  if (lv_event_get_code(e) != LV_EVENT_PRESSED) return;
  audio_gain += 0.05f;
  if (audio_gain > 1.0f) audio_gain = 1.0f;
  if (audio_i2s) audio_i2s->SetGain(audio_gain);
  update_volume_label();
  update_status(String("Volume: ") + (int)(audio_gain * 100.0f + 0.5f) + "%");
}

static void build_ui()
{
  lv_obj_t *scr = lv_scr_act();
  lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_bg_color(scr, lv_color_hex(0x10131A), 0);
  lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

  lv_obj_t *header = lv_obj_create(scr);
  lv_obj_set_pos(header, 0, 0);
  lv_obj_set_size(header, SCREEN_W, HEADER_H);
  lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_radius(header, 0, 0);
  lv_obj_set_style_border_width(header, 0, 0);
  lv_obj_set_style_pad_all(header, 4, 0);
  lv_obj_set_style_bg_color(header, lv_color_hex(0x112A46), 0);
  lv_obj_set_style_bg_opa(header, LV_OPA_COVER, 0);

  title_label = lv_label_create(header);
  lv_label_set_text(title_label, "LVGL Music Player");
  lv_obj_align(title_label, LV_ALIGN_LEFT_MID, 4, 0);

  count_label = lv_label_create(header);
  lv_label_set_text(count_label, "0 files");
  lv_obj_align(count_label, LV_ALIGN_RIGHT_MID, -4, 0);

  song_list = lv_list_create(scr);
  lv_obj_set_pos(song_list, 0, LIST_TOP);
  lv_obj_set_size(song_list, SCREEN_W, LIST_HEIGHT);
  lv_obj_set_style_radius(song_list, 0, 0);
  lv_obj_set_style_border_width(song_list, 0, 0);
  lv_obj_set_style_shadow_width(song_list, 0, 0);
  lv_obj_set_style_outline_width(song_list, 0, 0);
  lv_obj_set_style_bg_color(song_list, lv_color_hex(0x171A20), 0);
  lv_obj_set_style_bg_opa(song_list, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_row(song_list, 2, 0);
  lv_obj_set_style_pad_all(song_list, 2, 0);
  lv_obj_clear_flag(song_list, LV_OBJ_FLAG_SCROLL_MOMENTUM);
  lv_obj_clear_flag(song_list, LV_OBJ_FLAG_SCROLL_ELASTIC);
  lv_obj_clear_flag(song_list, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *controls = lv_obj_create(scr);
  lv_obj_set_pos(controls, 0, CONTROLS_TOP);
  lv_obj_set_size(controls, SCREEN_W, CONTROLS_H);
  lv_obj_clear_flag(controls, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_radius(controls, 0, 0);
  lv_obj_set_style_border_width(controls, 0, 0);
  lv_obj_set_style_shadow_width(controls, 0, 0);
  lv_obj_set_style_outline_width(controls, 0, 0);
  lv_obj_set_style_pad_all(controls, 4, 0);
  lv_obj_set_style_bg_color(controls, lv_color_hex(0x2A2E35), 0);
  lv_obj_set_style_bg_opa(controls, LV_OPA_COVER, 0);

  status_label = lv_label_create(controls);
  lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(status_label, SCREEN_W - 80);
  lv_label_set_text(status_label, HINT_TEXT);
  lv_obj_align(status_label, LV_ALIGN_TOP_LEFT, 2, 0);

  volume_label = lv_label_create(controls);
  lv_obj_align(volume_label, LV_ALIGN_TOP_RIGHT, -2, 0);
  update_volume_label();

  lv_obj_t *row = lv_obj_create(controls);
  lv_obj_set_pos(row, 2, 18);
  lv_obj_set_size(row, SCREEN_W - 4, 30);
  lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_radius(row, 0, 0);
  lv_obj_set_style_border_width(row, 0, 0);
  lv_obj_set_style_pad_all(row, 0, 0);
  lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  lv_obj_t *prev_btn = lv_btn_create(row);
  lv_obj_set_size(prev_btn, 44, 28);
  lv_obj_add_event_cb(prev_btn, prev_btn_event_cb, LV_EVENT_PRESSED, nullptr);
  lv_obj_t *prev_label = lv_label_create(prev_btn);
  lv_label_set_text(prev_label, "Prev");
  lv_obj_center(prev_label);

  lv_obj_t *play_btn = lv_btn_create(row);
  lv_obj_set_size(play_btn, 72, 28);
  lv_obj_add_event_cb(play_btn, play_btn_event_cb, LV_EVENT_PRESSED, nullptr);
  play_btn_label = lv_label_create(play_btn);
  lv_label_set_text(play_btn_label, "Play");
  lv_obj_center(play_btn_label);

  lv_obj_t *next_btn = lv_btn_create(row);
  lv_obj_set_size(next_btn, 44, 28);
  lv_obj_add_event_cb(next_btn, next_btn_event_cb, LV_EVENT_PRESSED, nullptr);
  lv_obj_t *next_label = lv_label_create(next_btn);
  lv_label_set_text(next_label, "Next");
  lv_obj_center(next_label);

  lv_obj_t *vol_down_btn = lv_btn_create(row);
  lv_obj_set_size(vol_down_btn, 28, 28);
  lv_obj_add_event_cb(vol_down_btn, vol_down_btn_event_cb, LV_EVENT_PRESSED, nullptr);
  lv_obj_t *vol_down_label = lv_label_create(vol_down_btn);
  lv_label_set_text(vol_down_label, "-");
  lv_obj_center(vol_down_label);

  lv_obj_t *vol_up_btn = lv_btn_create(row);
  lv_obj_set_size(vol_up_btn, 28, 28);
  lv_obj_add_event_cb(vol_up_btn, vol_up_btn_event_cb, LV_EVENT_PRESSED, nullptr);
  lv_obj_t *vol_up_label = lv_label_create(vol_up_btn);
  lv_label_set_text(vol_up_label, "+");
  lv_obj_center(vol_up_label);

  lv_obj_t *progress = lv_obj_create(scr);
  lv_obj_set_pos(progress, 0, PROGRESS_TOP);
  lv_obj_set_size(progress, SCREEN_W, PROGRESS_H);
  lv_obj_clear_flag(progress, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_radius(progress, 0, 0);
  lv_obj_set_style_border_width(progress, 0, 0);
  lv_obj_set_style_shadow_width(progress, 0, 0);
  lv_obj_set_style_outline_width(progress, 0, 0);
  lv_obj_set_style_pad_all(progress, 4, 0);
  lv_obj_set_style_bg_color(progress, lv_color_hex(0x000000), 0);
  lv_obj_set_style_bg_opa(progress, LV_OPA_COVER, 0);

  progress_label = lv_label_create(progress);
  lv_label_set_text(progress_label, "00:00 / 03:00");
  lv_obj_align(progress_label, LV_ALIGN_TOP_LEFT, 4, 0);

  progress_bar = lv_bar_create(progress);
  lv_obj_set_size(progress_bar, SCREEN_W - 16, 12);
  lv_obj_align(progress_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_bar_set_range(progress_bar, 0, 1000);
  lv_bar_set_value(progress_bar, 0, LV_ANIM_OFF);

  lv_style_init(&style_song_checked);
  lv_style_set_bg_opa(&style_song_checked, LV_OPA_COVER);
  lv_style_set_bg_color(&style_song_checked, lv_color_hex(0x334B66));
  lv_style_set_text_color(&style_song_checked, lv_color_white());
  lv_style_set_border_width(&style_song_checked, 0);
  lv_style_set_shadow_width(&style_song_checked, 0);
  lv_style_set_outline_width(&style_song_checked, 0);
}

static void populate_song_list()
{
  lv_obj_clean(song_list);
  for (int i = 0; i < MAX_SONGS; i++) {
    song_buttons[i] = nullptr;
  }

  for (int i = 0; i < song_count; i++) {
    String label = short_name(songs[i]);
    if (label.length() > 34) label = label.substring(0, 34) + "~";

    lv_obj_t *btn = lv_list_add_btn(song_list, nullptr, label.c_str());

    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_outline_width(btn, 0, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1C2028), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_CHECKED);

    lv_obj_add_flag(btn, LV_OBJ_FLAG_CHECKABLE);
    lv_obj_add_event_cb(btn, song_item_event_cb, LV_EVENT_PRESSED, (void *)(uintptr_t)i);
    lv_obj_add_style(btn, &style_song_checked, LV_STATE_CHECKED);
    song_buttons[i] = btn;
  }

  if (song_count > 0) {
    select_song(0);
  }
}

static void touch_calibrate()
{
  uint16_t cal_data[5];
  uint8_t cal_data_ok = 0;

  if (!SPIFFS.begin(true)) {
    Serial.println("SPIFFS mount failed");
  }

  if (SPIFFS.exists(CALIBRATION_FILE)) {
    if (REPEAT_CAL) {
      SPIFFS.remove(CALIBRATION_FILE);
    } else {
      File f = SPIFFS.open(CALIBRATION_FILE, "r");
      if (f) {
        if (f.readBytes((char *)cal_data, 14) == 14) {
          cal_data_ok = 1;
        }
        f.close();
      }
    }
  }

  if (cal_data_ok && !REPEAT_CAL) {
    tft.setTouch(cal_data);
    Serial.printf("Loaded calData: {%u, %u, %u, %u, %u}\n",
                  cal_data[0], cal_data[1], cal_data[2], cal_data[3], cal_data[4]);
    return;
  }

  if (!REPEAT_CAL) {
    tft.setTouch((uint16_t *)DEFAULT_TOUCH_CAL);
    Serial.printf("Using default calData: {%u, %u, %u, %u, %u}\n",
                  DEFAULT_TOUCH_CAL[0], DEFAULT_TOUCH_CAL[1], DEFAULT_TOUCH_CAL[2],
                  DEFAULT_TOUCH_CAL[3], DEFAULT_TOUCH_CAL[4]);
    return;
  }

  tft.fillScreen(TFT_BLACK);
  tft.setCursor(20, 0);
  tft.setTextFont(2);
  tft.setTextSize(1);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.println("Touch corners as indicated");

  tft.setTextFont(1);
  tft.println();

  if (REPEAT_CAL) {
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.println("Set REPEAT_CAL to false to stop this running again!");
  }

  tft.calibrateTouch(cal_data, TFT_MAGENTA, TFT_BLACK, 15);
  tft.setTouch(cal_data);

  Serial.println("Calibration complete!");
  Serial.printf("Copy this into calibration storage: {%u, %u, %u, %u, %u}\n",
                cal_data[0], cal_data[1], cal_data[2], cal_data[3], cal_data[4]);

  File f = SPIFFS.open(CALIBRATION_FILE, "w");
  if (f) {
    f.write((const unsigned char *)cal_data, 14);
    f.close();
  }
}

static void my_disp_flush(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p)
{
  uint32_t w = (area->x2 - area->x1 + 1);
  uint32_t h = (area->y2 - area->y1 + 1);

  // Use a synchronous flush path for stability on this board.
  tft.startWrite();
  tft.setAddrWindow(area->x1, area->y1, w, h);
  tft.pushColors((uint16_t *)&color_p->full, w * h, true);
  tft.endWrite();

  lv_disp_flush_ready(disp);
}

static void my_touchpad_read(lv_indev_drv_t *indev_driver, lv_indev_data_t *data)
{
  (void)indev_driver;
  static uint32_t last_log_ms = 0;
  static int16_t last_x = -1;
  static int16_t last_y = -1;

  uint16_t touchX, touchY;
  bool touched = tft.getTouch(&touchX, &touchY, TOUCH_Z_THRESHOLD);

  if (!touched) {
    data->state = LV_INDEV_STATE_REL;
  } else {
    data->state = LV_INDEV_STATE_PR;
    data->point.x = touchX;
    data->point.y = touchY;

    if (touch_debug_log) {
      uint32_t now = millis();
      int dx = (int)touchX - last_x;
      int dy = (int)touchY - last_y;
      if ((now - last_log_ms) > 40 || (dx * dx + dy * dy) > 16) {
        Serial.print("Data x ");
        Serial.println(touchX);
        Serial.print("Data y ");
        Serial.println(touchY);
        last_log_ms = now;
        last_x = (int16_t)touchX;
        last_y = (int16_t)touchY;
      }
    }
  }
}

static void lvgl_init_display_and_input()
{
  buf1 = (lv_color_t *)heap_caps_malloc(sizeof(lv_color_t) * SCREEN_W * 200, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  buf2 = (lv_color_t *)heap_caps_malloc(sizeof(lv_color_t) * SCREEN_W * 200, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

  if (buf1 && buf2) {
    lv_disp_draw_buf_init(&draw_buf, buf1, buf2, SCREEN_W * 200);
    Serial.println("LVGL draw buffers: DMA double buffer");
  } else {
    Serial.println("LVGL draw buffers: fallback single buffer");
    lv_disp_draw_buf_init(&draw_buf, fallback_buf, nullptr, SCREEN_W * 40);
  }

  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = SCREEN_W;
  disp_drv.ver_res = SCREEN_H;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touchpad_read;
  indev_drv.scroll_limit = 30;
  indev_drv.long_press_time = 450;
  lv_indev_drv_register(&indev_drv);
}

static void debug_probe_touch_raw()
{
  if (!touch_debug_log) return;

  static uint32_t last_alive_ms = 0;
  static uint32_t last_probe_ms = 0;
  static uint32_t last_z_log_ms = 0;
  static uint32_t last_raw_log_ms = 0;

  uint32_t now = millis();
  if (now - last_alive_ms >= 2000) {
    Serial.println("DBG alive");
    last_alive_ms = now;
  }

  if (now - last_probe_ms < 20) return;
  last_probe_ms = now;

  uint16_t z = tft.getTouchRawZ();
  if (z > 0 && (now - last_z_log_ms) > 100) {
    Serial.printf("RAW z=%u\n", z);
    last_z_log_ms = now;
  }

  if (z > TOUCH_Z_THRESHOLD) {
    uint16_t rx = 0;
    uint16_t ry = 0;
    if (tft.getTouchRaw(&rx, &ry) && (now - last_raw_log_ms) > 40) {
      Serial.printf("RAW xy=%u,%u z=%u\n", rx, ry, z);
      last_raw_log_ms = now;
    }
  }
}

static void ui_timer_cb(lv_timer_t *timer)
{
  (void)timer;
  update_progress_ui();
  if (is_playing && (millis() - track_started_ms) >= track_duration_ms) {
    stop_playback();
  }
}

void setup()
{
  Serial.begin(115200);
  delay(300);
  Serial.println("Touch debug logging: OFF");

  pinMode(TFT_BL_PIN, OUTPUT);
  digitalWrite(TFT_BL_PIN, HIGH);
  // Don't drive buzzer GPIO as digital when INTERNAL_DAC audio is active.
  pinMode(BUZZER_PIN, INPUT);

  tft.begin();
  tft.setRotation(0);
  // Keep TFT init conservative; DMA flush path is disabled for stability.

  touch_calibrate();

  lv_init();
  lvgl_init_display_and_input();

  bool sd_ok = init_sd();
  if (!sd_ok) {
    Serial.println("SD init failed");
  } else {
    File root = SD.open("/");
    if (root) {
      collect_mp3_files(root, "/");
      root.close();
    }
    Serial.printf("SD OK, MP3 files found: %d\n", song_count);
  }

  build_ui();
  populate_song_list();
  update_header();
  update_play_button();
  update_status(song_count > 0 ? HINT_TEXT : "No MP3 files found");
  update_progress_ui();

  lv_timer_create(ui_timer_cb, 800, nullptr);

  Serial.println("Setup done");
}

void loop()
{
  static uint32_t last_lv_ms = 0;

  if (is_playing && mp3) {
    bool keep_running = true;
    for (int i = 0; i < 32; i++) {
      if (!mp3->isRunning() || !mp3->loop()) {
        keep_running = false;
        break;
      }
    }
    if (!keep_running) {
      stop_playback();
    }
  }

  uint32_t now = millis();
  uint32_t lv_period = is_playing ? 16 : 5;
  if (now - last_lv_ms >= lv_period) {
    lv_timer_handler();
    last_lv_ms = now;
  }

  if (touch_debug_log && !is_playing) {
    debug_probe_touch_raw();
  }
  if (is_playing) {
    delay(0);
  } else {
    delay(1);
  }
}
