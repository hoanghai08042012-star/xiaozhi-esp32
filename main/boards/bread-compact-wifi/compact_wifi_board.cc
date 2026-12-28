#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "led/single_led.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <time.h>
#include <sys/time.h>
#include <string>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiBoard"

struct RelayTimerCtx {
    int channel;
    bool target_state;
    esp_timer_handle_t timer;
};

class CompactWifiBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    Button touch_button_;
    Button volume_up_button_;
    Button volume_down_button_;

    esp_timer_handle_t alarm_timer_ = nullptr;
    std::string alarm_label_ = "Bao thuc!";

    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = 0x3C,
            .scl_speed_hz = 100 * 1000,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 0,
            },
        };

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install OLED driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

#ifdef SH1106
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh1106(panel_io_, &panel_config, &panel_));
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
#endif
        ESP_LOGI(TAG, "OLED driver installed");

        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
        touch_button_.OnPressDown([this]() {
            Application::GetInstance().StartListening();
        });
        touch_button_.OnPressUp([this]() {
            Application::GetInstance().StopListening();
        });

        volume_up_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) volume = 100;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) volume = 0;
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }

    static void RelayTimerCallback(void* arg) {
        RelayTimerCtx* ctx = static_cast<RelayTimerCtx*>(arg);
        static gpio_num_t relays[8] = {
            RELAY_1_GPIO, RELAY_2_GPIO, RELAY_3_GPIO, RELAY_4_GPIO,
            RELAY_5_GPIO, RELAY_6_GPIO, RELAY_7_GPIO, RELAY_8_GPIO
        };
        if (ctx->channel >= 1 && ctx->channel <= 8) {
            gpio_set_level(relays[ctx->channel - 1], ctx->target_state ? 1 : 0);
            ESP_LOGI(TAG, "Hen gio thuc thi: Thiet bi %d -> %s", ctx->channel, ctx->target_state ? "BAT" : "TAT");
        }
        esp_timer_delete(ctx->timer);
        delete ctx;
    }

    static void AlarmTimerCallback(void* arg) {
        CompactWifiBoard* self = static_cast<CompactWifiBoard*>(arg);
        ESP_LOGI(TAG, "DEN GIO BAO THUC: %s", self->alarm_label_.c_str());
        if (self->GetDisplay()) {
            self->GetDisplay()->ShowNotification("BAO THUC: " + self->alarm_label_);
        }
        // Tự động đánh thức trợ lý AI để phát âm thanh thông báo báo thức
        Application::GetInstance().ToggleChatState();
    }

    void InitializeTools() {
        // Cài đặt múi giờ Việt Nam (UTC+7)
        setenv("TZ", "ICT-7", 1);
        tzset();

        static gpio_num_t relays[8] = {
            RELAY_1_GPIO, RELAY_2_GPIO, RELAY_3_GPIO, RELAY_4_GPIO,
            RELAY_5_GPIO, RELAY_6_GPIO, RELAY_7_GPIO, RELAY_8_GPIO
        };
        for (int i = 0; i < 8; i++) {
            gpio_reset_pin(relays[i]);
            gpio_set_direction(relays[i], GPIO_MODE_OUTPUT);
            gpio_set_level(relays[i], 0);
        }

        auto& mcp_server = McpServer::GetInstance();

        // 1. Bật/Tắt từng thiết bị ngay lập tức (1-8)
        mcp_server.AddTool("self.smart_home.control_relay",
            "Bật hoặc tắt một thiết bị điện ngay lập tức (Relay từ 1 đến 8)",
            PropertyList({
                Property("channel", kPropertyTypeInteger, 1, 8),
                Property("state", kPropertyTypeBoolean)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                int channel = properties["channel"].value<int>();
                bool state = properties["state"].value<bool>();
                gpio_set_level(relays[channel - 1], state ? 1 : 0);
                return true;
            });

        // 2. Bật/Tắt toàn bộ 8 thiết bị cùng lúc
        mcp_server.AddTool("self.smart_home.control_all",
            "Bật hoặc tắt toàn bộ 8 thiết bị điện cùng lúc",
            PropertyList({
                Property("state", kPropertyTypeBoolean)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                bool state = properties["state"].value<bool>();
                for (int i = 0; i < 8; i++) {
                    gpio_set_level(relays[i], state ? 1 : 0);
                }
                return true;
            });

        // 3. Hẹn giờ bật/tắt thiết bị sau N giây (AI tự tính số giây từ câu nói của người dùng)
        mcp_server.AddTool("self.smart_home.schedule_relay",
            "Hẹn giờ bật hoặc tắt một thiết bị điện (1 đến 8) sau một khoảng thời gian tính bằng giây (delay_seconds)",
            PropertyList({
                Property("channel", kPropertyTypeInteger, 1, 8),
                Property("state", kPropertyTypeBoolean),
                Property("delay_seconds", kPropertyTypeInteger, 1, 86400)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                int channel = properties["channel"].value<int>();
                bool state = properties["state"].value<bool>();
                int delay_sec = properties["delay_seconds"].value<int>();

                RelayTimerCtx* ctx = new RelayTimerCtx{channel, state, nullptr};
                esp_timer_create_args_t timer_args = {
                    .callback = &CompactWifiBoard::RelayTimerCallback,
                    .arg = ctx,
                    .dispatch_method = ESP_TIMER_TASK,
                    .name = "relay_sched"
                };
                if (esp_timer_create(&timer_args, &ctx->timer) == ESP_OK) {
                    esp_timer_start_once(ctx->timer, (uint64_t)delay_sec * 1000000ULL);
                    return std::string("Đã hẹn giờ thiết bị ") + std::to_string(channel) +
                           (state ? " BẬT" : " TẮT") + " sau " + std::to_string(delay_sec) + " giây.";
                }
                delete ctx;
                return std::string("Lỗi tạo hẹn giờ.");
            });

        // 4. Đặt báo thức theo giờ:phút (24h, múi giờ Việt Nam) hoặc sau N giây
        mcp_server.AddTool("self.alarm.set_alarm",
            "Đặt báo thức theo giờ và phút (định dạng 24h, ví dụ hour=6, minute=30) kèm lời nhắc",
            PropertyList({
                Property("hour", kPropertyTypeInteger, 0, 23),
                Property("minute", kPropertyTypeInteger, 0, 59),
                Property("label", kPropertyTypeString)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                int target_hour = properties["hour"].value<int>();
                int target_min = properties["minute"].value<int>();
                alarm_label_ = properties["label"].value<std::string>();

                time_t now;
                struct tm timeinfo;
                time(&now);
                localtime_r(&now, &timeinfo);

                // Tính số giây từ hiện tại đến giờ báo thức
                int now_sec = timeinfo.tm_hour * 3600 + timeinfo.tm_min * 60 + timeinfo.tm_sec;
                int target_sec = target_hour * 3600 + target_min * 60;
                int diff_sec = target_sec - now_sec;
                if (diff_sec <= 0) {
                    diff_sec += 86400; // Nếu giờ đã qua trong ngày thì tự hẹn sang ngày mai
                }

                if (alarm_timer_ != nullptr) {
                    esp_timer_stop(alarm_timer_);
                    esp_timer_delete(alarm_timer_);
                    alarm_timer_ = nullptr;
                }

                esp_timer_create_args_t alarm_args = {
                    .callback = &CompactWifiBoard::AlarmTimerCallback,
                    .arg = this,
                    .dispatch_method = ESP_TIMER_TASK,
                    .name = "daily_alarm"
                };
                if (esp_timer_create(&alarm_args, &alarm_timer_) == ESP_OK) {
                    esp_timer_start_once(alarm_timer_, (uint64_t)diff_sec * 1000000ULL);
                    if (GetDisplay()) {
                        GetDisplay()->ShowNotification("Hen: " + std::to_string(target_hour) + ":" +
                            (target_min < 10 ? "0" : "") + std::to_string(target_min));
                    }
                    return std::string("Đã đặt báo thức lúc ") + std::to_string(target_hour) + ":" +
                           (target_min < 10 ? "0" : "") + std::to_string(target_min) + " (" + alarm_label_ + ").";
                }
                return std::string("Không thể đặt báo thức.");
            });

        // 5. Hủy báo thức đang đặt
        mcp_server.AddTool("self.alarm.cancel_alarm",
            "Hủy báo thức đang hẹn trên thiết bị",
            PropertyList(),
            [this](const PropertyList& properties) -> ReturnValue {
                if (alarm_timer_ != nullptr) {
                    esp_timer_stop(alarm_timer_);
                    esp_timer_delete(alarm_timer_);
                    alarm_timer_ = nullptr;
                    if (GetDisplay()) {
                        GetDisplay()->ShowNotification("Da huy bao thuc");
                    }
                    return std::string("Đã hủy báo thức.");
                }
                return std::string("Hiện không có báo thức nào đang bật.");
            });
    }

public:
    CompactWifiBoard() :
        boot_button_(BOOT_BUTTON_GPIO),
        touch_button_(TOUCH_BUTTON_GPIO),
        volume_up_button_(VOLUME_UP_BUTTON_GPIO),
        volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeButtons();
        InitializeTools();
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
};

DECLARE_BOARD(CompactWifiBoard);
