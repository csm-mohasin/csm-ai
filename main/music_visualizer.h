#ifndef MUSIC_VISUALIZER_H
#define MUSIC_VISUALIZER_H

// MAHI AI: gaan bajar shomoy OLED-e audio-r sathe nachano spectrum visualizer.
//  - 4 ta style nijei bodlay (14 sec por por): LED-bar, mirror, fine-line, waveform
//  - beat-e underline mota hoy + board-er RGB LED gaan-er sathe color bodlay
//  - gaan-er naam (scroll) + somoy
//  - Asol audio theke hishab kore (Goertzel), tai gaan-er beat-er sathe nache.
//  - MusicPlayer gaan shuru korar age Arm(title) dake; audio_service.cc-er ek line Feed() dake.
//  - Gaan shesh/stop hole (device Notifying theke berole) nijei overlay shorey nei.

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "board.h"
#include "display.h"
#include "led/led.h"

class MusicVisualizer {
public:
    // Gaan shuru hobe -- overlay prostut koro (audio ashle dekhabe).
    static void Arm(const std::string& title) {
        State& s = S();
        s.title = Clean(title);
        s.new_title.store(true);
        s.fed_once.store(false);
        s.arm_us.store(esp_timer_get_time());
        s.armed.store(true);
        ESP_LOGI(TAG, "Armed: %s", s.title.c_str());
        if (!s.task_started.exchange(true)) {
            if (xTaskCreate(&MusicVisualizer::Task, "viz", 8192, nullptr, 2, nullptr) != pdPASS) {
                s.task_started.store(false);
                s.armed.store(false);
                ESP_LOGE(TAG, "Could not start visualizer task");
            }
        }
    }

    // audio_service.cc theke, prottek decoded PCM frame-e (mono int16) dakbe. Khub halka.
    static void Feed(const int16_t* pcm, size_t n, int sample_rate) {
        State& s = S();
        if (!s.armed.load(std::memory_order_relaxed) || n == 0) return;
        uint32_t w = s.wr.load(std::memory_order_relaxed);
        for (size_t i = 0; i < n; i++) s.ring[(w + i) & (kRing - 1)] = pcm[i];
        s.rate.store(sample_rate > 0 ? sample_rate : 24000, std::memory_order_relaxed);
        s.last_feed_us.store(esp_timer_get_time(), std::memory_order_relaxed);
        s.wr.store(w + (uint32_t)n, std::memory_order_release);
        s.fed_once.store(true, std::memory_order_relaxed);
    }

private:
    static constexpr const char* TAG = "MusicViz";
    static constexpr int kRing = 2048;        // power of two
    static constexpr int kN = 512;            // Goertzel window
    static constexpr int kBands = 16;
    static constexpr int kWave = 64;
    static constexpr int kStyles = 4;
    static constexpr int64_t kStyleUs = 14000000;   // 14 sec por por style bodlay
    static constexpr int kSegs = 7;           // LED segment shonkha
    static constexpr int kCell = 6;           // 5 px lit + 1 px gap
    static constexpr int kAreaBottom = 64;    // bar area: y 22..63
    static constexpr int kFrameMs = 50;       // ~20 fps
    static constexpr int64_t kStallUs = 60000000;    // 60 s audio nai -> stream atke geche, bondho
    static constexpr int64_t kNoStartUs = 6000000;   // 6 s-e Notifying na hole give up

    struct State {
        std::atomic<bool> armed{false};
        std::atomic<bool> fed_once{false};
        std::atomic<bool> new_title{false};
        std::atomic<bool> task_started{false};
        std::atomic<int64_t> arm_us{0};
        std::atomic<int64_t> last_feed_us{0};
        std::atomic<int> rate{24000};
        std::atomic<uint32_t> wr{0};
        int16_t ring[kRing] = {0};
        std::string title;
    };
    static State& S() {
        static State s;
        return s;
    }

    static std::string Clean(const std::string& in) {
        std::string out;
        for (char c : in) {
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '_' || c == '.') {
                out += (c == '_' ? ' ' : c);
            }
            if (out.size() >= 40) break;
        }
        return out.empty() ? std::string("MUSIC") : out;
    }

    // ---------- spectrum ----------
    struct Spectrum {
        float hann[kN];
        float freq[kBands];
        float bar[kBands];
        float peak[kBands];
        int hold[kBands];
        float ref = 1.0f;
        float wave[kWave] = {0};
        float x[kN];        // Goertzel input (stack-e na rekhe ekhane -- frame-size limit)
        float mag[kBands];
        float wave_ref = 3000.0f;
        float bass_avg = 0;
        int beat = 0;       // beat-er por koyta frame 'beat' dekhabe
        int cooldown = 0;
        float level = 0;    // gor level 0..1
        Spectrum() {
            for (int i = 0; i < kN; i++) hann[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / (kN - 1));
            for (int b = 0; b < kBands; b++) {
                freq[b] = 70.0f * powf(9000.0f / 70.0f, (float)b / (kBands - 1));
                bar[b] = peak[b] = 0;
                hold[b] = 0;
            }
        }
    };

    static void Analyze(Spectrum& sp, int rate, bool have_audio) {
        State& s = S();
        float* x = sp.x;
        bool ok = have_audio;
        if (ok) {
            uint32_t w = s.wr.load(std::memory_order_acquire);
            uint32_t start = w - kN;
            for (int i = 0; i < kN; i++) x[i] = (float)s.ring[(start + i) & (kRing - 1)] * sp.hann[i];
        }
        float* mag = sp.mag;
        float frame_max = 0;
        for (int b = 0; b < kBands; b++) {
            if (!ok) { mag[b] = 0; continue; }
            // prottek band-e 3 ta kachakachi frequency dekhe sobcheye jore-ta nei (pure tone-o jeno dhora pore)
            float best = 0;
            for (int k = -1; k <= 1; k++) {
                float f = sp.freq[b] * powf(1.13f, (float)k);
                if (f > 0.45f * rate) f = 0.45f * rate;
                float coeff = 2.0f * cosf(2.0f * (float)M_PI * f / rate);
                float s1 = 0, s2 = 0;
                for (int i = 0; i < kN; i++) {
                    float s0 = x[i] + coeff * s1 - s2;
                    s2 = s1;
                    s1 = s0;
                }
                float p = s1 * s1 + s2 * s2 - coeff * s1 * s2;
                float m = sqrtf(p > 0 ? p : 0);
                if (m > best) best = m;
            }
            mag[b] = best;
            if (mag[b] > frame_max) frame_max = mag[b];
        }
        // auto gain: dhire dhire komen, jore beshi gaan-e barhe
        sp.ref = fmaxf(sp.ref * 0.995f, fmaxf(frame_max, 3000.0f));
        float rawbass = 0;
        for (int b = 0; b < kBands; b++) {
            float lvl = 0;
            if (mag[b] > 1.0f) {
                float db = 20.0f * log10f(mag[b] / sp.ref);       // <= 0
                lvl = (db + 34.0f) / 34.0f;                       // top 34 dB dekhao
                lvl += 0.015f * b;                                // hoalka treble tilt
            }
            if (lvl < 0) lvl = 0;
            if (lvl > 1) lvl = 1;
            if (b < 4) rawbass += lvl;
            if (lvl >= sp.bar[b]) sp.bar[b] = lvl;                // jhat kore uthe
            else sp.bar[b] = fmaxf(lvl, sp.bar[b] - 0.09f);       // dhire namey
            if (sp.bar[b] >= sp.peak[b]) {
                sp.peak[b] = sp.bar[b];
                sp.hold[b] = 10;
            } else if (sp.hold[b] > 0) {
                sp.hold[b]--;
            } else {
                sp.peak[b] = fmaxf(sp.bar[b], sp.peak[b] - 0.035f);
            }
        }
        // gor level + beat (bass-e hotat joray hole)
        float sum = 0;
        for (int b = 0; b < kBands; b++) sum += sp.bar[b];
        sp.level = sum / kBands;
        float bass = rawbass / 4.0f;   // smoothing-er age-r bass (beat dhorte)
        if (sp.cooldown > 0) sp.cooldown--;
        if (sp.beat > 0) sp.beat--;
        if (ok && sp.cooldown == 0 && bass > sp.bass_avg * 1.3f + 0.06f) {
            sp.beat = 3;
            sp.cooldown = 4;
        }
        sp.bass_avg = sp.bass_avg * 0.9f + bass * 0.1f;
        // waveform: 512 sample theke 64 point
        float wmax = 0;
        for (int i = 0; i < kWave; i++) {
            float acc = 0;
            if (ok) {
                uint32_t w = s.wr.load(std::memory_order_acquire);
                uint32_t start = w - kN;
                for (int j = 0; j < 8; j++) acc += (float)s.ring[(start + i * 8 + j) & (kRing - 1)];
                acc /= 8.0f;
            }
            sp.wave[i] = acc;
            if (fabsf(acc) > wmax) wmax = fabsf(acc);
        }
        sp.wave_ref = fmaxf(sp.wave_ref * 0.99f, fmaxf(wmax, 2500.0f));
        for (int i = 0; i < kWave; i++) {
            float v = sp.wave[i] / sp.wave_ref;
            sp.wave[i] = v > 1 ? 1 : (v < -1 ? -1 : v);
        }
    }

    // ---------- LVGL overlay ----------
    struct Ui {
        lv_obj_t* root = nullptr;
        lv_obj_t* title = nullptr;
        lv_obj_t* time = nullptr;
        lv_obj_t* rule = nullptr;
        lv_obj_t* mode[kStyles] = {};
        // style 0: LED bar
        lv_obj_t* bars[kBands] = {};
        lv_obj_t* caps[kBands] = {};
        lv_obj_t* gaps[kSegs] = {};
        // style 1: mirror
        lv_obj_t* mir[kBands] = {};
        lv_obj_t* mid = nullptr;
        // style 2: fine line
        lv_obj_t* fine[32] = {};
        // style 3: waveform
        lv_obj_t* wave = nullptr;
        lv_point_precise_t pts[kWave];
        lv_color_t fg, bg;
        int style = 0;
        int64_t style_us = 0;
        float hue = 0;
    };

    static lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h, lv_color_t c) {
        lv_obj_t* o = lv_obj_create(parent);
        lv_obj_remove_style_all(o);
        lv_obj_set_pos(o, x, y);
        lv_obj_set_size(o, w, h);
        lv_obj_set_style_bg_color(o, c, 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        return o;
    }
    static lv_obj_t* Layer(lv_obj_t* parent, int W, int H) {
        lv_obj_t* o = lv_obj_create(parent);
        lv_obj_remove_style_all(o);
        lv_obj_set_pos(o, 0, 0);
        lv_obj_set_size(o, W, H);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        return o;
    }

    static void BuildUi(Ui& ui, Display* d, const std::string& title, int64_t now) {
        lv_obj_t* scr = lv_screen_active();
        ui.fg = lv_obj_get_style_text_color(scr, LV_PART_MAIN);
        ui.bg = lv_color_eq(ui.fg, lv_color_black()) ? lv_color_white() : lv_color_black();
        const lv_font_t* font = lv_obj_get_style_text_font(scr, LV_PART_MAIN);
        int W = d->width(), H = d->height();
        ui.root = Box(lv_layer_top(), 0, 0, W, H, ui.bg);

        ui.title = lv_label_create(ui.root);
        lv_obj_set_style_text_font(ui.title, font, 0);
        lv_obj_set_style_text_color(ui.title, ui.fg, 0);
        lv_label_set_long_mode(ui.title, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_width(ui.title, 92);
        lv_obj_set_pos(ui.title, 2, 0);
        lv_label_set_text(ui.title, title.c_str());

        ui.time = lv_label_create(ui.root);
        lv_obj_set_style_text_font(ui.time, font, 0);
        lv_obj_set_style_text_color(ui.time, ui.fg, 0);
        lv_label_set_text(ui.time, "0:00");
        lv_obj_align(ui.time, LV_ALIGN_TOP_RIGHT, -2, 0);

        ui.rule = Box(ui.root, 2, 18, W - 4, 1, ui.fg);

        for (int m = 0; m < kStyles; m++) ui.mode[m] = Layer(ui.root, W, H);

        // style 0: LED segment bar + peak cap
        for (int i = 0; i < kBands; i++) {
            ui.bars[i] = Box(ui.mode[0], 1 + i * 8, kAreaBottom, 6, 0, ui.fg);
            ui.caps[i] = Box(ui.mode[0], 1 + i * 8, kAreaBottom - 5, 6, 2, ui.fg);
            lv_obj_add_flag(ui.caps[i], LV_OBJ_FLAG_HIDDEN);
        }
        for (int k = 0; k < kSegs; k++) ui.gaps[k] = Box(ui.mode[0], 0, kAreaBottom - kCell * (k + 1), W, 1, ui.bg);

        // style 1: mirror (majhkhan theke duidike), majhe pawla gap line
        for (int i = 0; i < kBands; i++) ui.mir[i] = Box(ui.mode[1], 1 + i * 8, 41, 6, 2, ui.fg);
        ui.mid = Box(ui.mode[1], 0, 42, W, 1, ui.bg);

        // style 2: fine line (32 ta soru line)
        for (int j = 0; j < 32; j++) ui.fine[j] = Box(ui.mode[2], j * 4, kAreaBottom - 1, 3, 1, ui.fg);

        // style 3: waveform
        for (int i = 0; i < kWave; i++) { ui.pts[i].x = i * 2; ui.pts[i].y = 42; }
        ui.wave = lv_line_create(ui.mode[3]);
        lv_obj_set_style_line_color(ui.wave, ui.fg, 0);
        lv_obj_set_style_line_width(ui.wave, 2, 0);
        lv_obj_set_style_line_rounded(ui.wave, true, 0);
        lv_line_set_points(ui.wave, ui.pts, kWave);
        lv_obj_set_pos(ui.wave, 0, 0);

        ui.style = 0;
        ui.style_us = now;
        SetStyle(ui, 0);
    }

    static void SetStyle(Ui& ui, int st) {
        ui.style = st;
        for (int m = 0; m < kStyles; m++) {
            if (m == st) lv_obj_remove_flag(ui.mode[m], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(ui.mode[m], LV_OBJ_FLAG_HIDDEN);
        }
    }

    static void UpdateUi(Ui& ui, const Spectrum& sp, int elapsed_s) {
        // underline beat-e mota hoy
        if (sp.beat > 0) { lv_obj_set_height(ui.rule, 3); lv_obj_set_y(ui.rule, 17); }
        else { lv_obj_set_height(ui.rule, 1); lv_obj_set_y(ui.rule, 18); }

        switch (ui.style) {
        case 0:
            for (int i = 0; i < kBands; i++) {
                int segs = (int)lroundf(sp.bar[i] * kSegs);
                if (segs < 0) segs = 0;
                if (segs > kSegs) segs = kSegs;
                int h = segs * kCell;
                lv_obj_set_height(ui.bars[i], h);
                lv_obj_set_y(ui.bars[i], kAreaBottom - h);
                int pk = (int)ceilf(sp.peak[i] * kSegs);
                if (pk > kSegs) pk = kSegs;
                if (pk > segs && pk >= 1) {
                    lv_obj_set_y(ui.caps[i], kAreaBottom - kCell * (pk - 1) - 5);
                    lv_obj_remove_flag(ui.caps[i], LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(ui.caps[i], LV_OBJ_FLAG_HIDDEN);
                }
            }
            break;
        case 1:
            for (int i = 0; i < kBands; i++) {
                int half = (int)lroundf(sp.bar[i] * 20.0f);
                if (half < 1) half = 1;
                lv_obj_set_height(ui.mir[i], half * 2);
                lv_obj_set_y(ui.mir[i], 42 - half);
            }
            break;
        case 2:
            for (int j = 0; j < 32; j++) {
                float pos = j * (kBands - 1) / 31.0f;
                int i0 = (int)pos;
                int i1 = i0 + 1 < kBands ? i0 + 1 : i0;
                float v = sp.bar[i0] + (sp.bar[i1] - sp.bar[i0]) * (pos - i0);
                int h = (int)lroundf(v * 41.0f);
                if (h < 1) h = 1;
                lv_obj_set_height(ui.fine[j], h);
                lv_obj_set_y(ui.fine[j], kAreaBottom - h);
            }
            break;
        default:
            for (int i = 0; i < kWave; i++) {
                float y = 42.0f - sp.wave[i] * 19.0f;
                ui.pts[i].y = (lv_value_precise_t)(y < 23 ? 23 : (y > 62 ? 62 : y));
            }
            lv_obj_set_style_line_width(ui.wave, sp.beat > 0 ? 3 : 2, 0);
            lv_line_set_points(ui.wave, ui.pts, kWave);
            break;
        }
        char buf[16];
        snprintf(buf, sizeof(buf), "%d:%02d", elapsed_s / 60, elapsed_s % 60);
        lv_label_set_text(ui.time, buf);
    }

    // ---------- board-er RGB LED (gaan-er sathe color bodlay) ----------
    static void HsvToRgb(float h, float s, float v, uint8_t& r, uint8_t& g, uint8_t& b) {
        float c = v * s, hh = fmodf(h, 360.0f) / 60.0f;
        float x = c * (1 - fabsf(fmodf(hh, 2.0f) - 1)), m = v - c, R = 0, G = 0, B = 0;
        if (hh < 1) { R = c; G = x; }
        else if (hh < 2) { R = x; G = c; }
        else if (hh < 3) { G = c; B = x; }
        else if (hh < 4) { G = x; B = c; }
        else if (hh < 5) { R = x; B = c; }
        else { R = c; B = x; }
        r = (uint8_t)((R + m) * 255); g = (uint8_t)((G + m) * 255); b = (uint8_t)((B + m) * 255);
    }
    // LED patch (ShowColor) na thakleo build jeno fail na kore -- template, tai SFINAE kaj kore
    template <typename T>
    static void SetLed(T* led, uint8_t r, uint8_t g, uint8_t b) {
        if constexpr (requires { led->ShowColor(r, g, b); }) {
            led->ShowColor(r, g, b);
        }
    }
    static void UpdateLed(Ui& ui, const Spectrum& sp) {
        Led* led = Board::GetInstance().GetLed();
        if (!led) return;
        ui.hue += 1.6f + sp.level * 5.0f + (sp.beat > 0 ? 14.0f : 0.0f);   // beat-e color lafiye jay
        float v = 0.06f + 0.34f * sp.level + (sp.beat > 0 ? 0.25f : 0.0f);   // max ~0.65 (LED joro hoy, chokh jalay na)
        uint8_t r, g, b;
        HsvToRgb(ui.hue, 1.0f, v > 0.65f ? 0.65f : v, r, g, b);
        SetLed(led, r, g, b);
    }

    static void Task(void*) {
        State& s = S();
        static Spectrum sp;
        static Ui ui;   // static: stack-e boro struct rakhbo na
        bool shown = false;
        bool seen_notifying = false;   // gaan-er mode (Notifying) ek bar dekha gele true
        int not_notifying_frames = 0;
        int64_t shown_us = 0;
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(kFrameMs));
            bool armed = s.armed.load();
            int64_t now = esp_timer_get_time();
            if (!armed) {
                if (shown) Remove(ui, shown);
                seen_notifying = false;
                not_notifying_frames = 0;
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
            // Gaan cholar shomoy device 'Notifying' obosthay thake. Sheta-i asol shesh-er shonket.
            // (audio-te chhoto gap hole -- jemon internet connect hocche -- visualizer bondho hobe na)
            bool notifying = Application::GetInstance().GetDeviceState() == kDeviceStateNotifying;
            if (notifying && !seen_notifying) ESP_LOGI(TAG, "Notifying state seen -> showing visualizer");
            if (notifying) {
                seen_notifying = true;
                not_notifying_frames = 0;
            } else if (seen_notifying) {
                if (++not_notifying_frames > 6) {          // ~0.3 sec Notifying noi -> gaan shesh/thamano
                    ESP_LOGI(TAG, "Left Notifying -> hide");
                    s.armed.store(false);
                    continue;
                }
            } else if (now - s.arm_us.load() > kNoStartUs) {   // gaan shuru-i hoy ni
                ESP_LOGW(TAG, "Never entered Notifying within 6 s -> give up");
                s.armed.store(false);
                continue;
            }
            if (!seen_notifying) continue;
            int64_t last = s.last_feed_us.load();
            if (s.fed_once.load() && now - last > kStallUs) {   // onek khon audio nai -- stream atke gele
                s.armed.store(false);
                continue;
            }
            bool have_audio = s.fed_once.load() && (now - last) < 400000;
            Display* d = Board::GetInstance().GetDisplay();
            if (!d) continue;
            Analyze(sp, s.rate.load(), have_audio);
            {
                DisplayLockGuard lock(d);
                if (!shown) {
                    ESP_LOGI(TAG, "Building overlay");
                    BuildUi(ui, d, s.title, now);
                    shown = true;
                    shown_us = now;
                    s.new_title.store(false);
                } else if (s.new_title.exchange(false)) {
                    lv_label_set_text(ui.title, s.title.c_str());
                    shown_us = now;
                    ui.style_us = now;
                }
                if (now - ui.style_us > kStyleUs) {
                    SetStyle(ui, (ui.style + 1) % kStyles);
                    ui.style_us = now;
                }
                UpdateUi(ui, sp, (int)((now - shown_us) / 1000000));
            }
            UpdateLed(ui, sp);
        }
    }

    static void Remove(Ui& ui, bool& shown) {
        Display* d = Board::GetInstance().GetDisplay();
        if (d) {
            DisplayLockGuard lock(d);
            if (ui.root) lv_obj_delete(ui.root);
        }
        ui.root = nullptr;   // BuildUi baki shob pointer abar set kore (temporary Ui bananor dorkar nei)
        shown = false;
        Led* led = Board::GetInstance().GetLed();
        if (led) led->OnStateChanged();   // LED ager obostha-e phire jay
    }
};

#endif  // MUSIC_VISUALIZER_H
