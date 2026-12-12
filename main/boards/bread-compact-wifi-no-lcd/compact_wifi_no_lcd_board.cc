#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "hongpei_tools.h"
#include "led/single_led.h"

#include <esp_log.h>
#include <driver/i2c_master.h>
#include <driver/i2s_std.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "CompactWifiAudioBoard"

class CompactWifiNoLcdBoard : public WifiBoard {
private:
    Button boot_button_;
    NoDisplay no_display_;
    Display* display_ = &no_display_;

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
    }

    void InitializeDisplay() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = I2C_NUM_0,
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
        i2c_master_bus_handle_t bus = nullptr;
        if (i2c_new_master_bus(&bus_config, &bus) != ESP_OK) {
            ESP_LOGW(TAG, "OLED I2C bus unavailable; running without display");
            return;
        }

        uint8_t address = 0x3C;
        if (i2c_master_probe(bus, address, 100) != ESP_OK) {
            address = 0x3D;
            if (i2c_master_probe(bus, address, 100) != ESP_OK) {
                ESP_LOGI(TAG, "No OLED detected at 0x3C/0x3D; running without display");
                return;
            }
        }

        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = address,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 0,
            },
            .scl_speed_hz = 400 * 1000,
        };
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        if (esp_lcd_new_panel_io_i2c(bus, &io_config, &panel_io) != ESP_OK) {
            ESP_LOGW(TAG, "OLED panel IO creation failed; running without display");
            return;
        }

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;
        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

        esp_lcd_panel_handle_t panel = nullptr;
#ifdef SH1106
        esp_err_t err = esp_lcd_new_panel_sh1106(panel_io, &panel_config, &panel);
#else
        esp_err_t err = esp_lcd_new_panel_ssd1306(panel_io, &panel_config, &panel);
#endif
        if (err != ESP_OK || esp_lcd_panel_reset(panel) != ESP_OK ||
            esp_lcd_panel_init(panel) != ESP_OK ||
            esp_lcd_panel_invert_color(panel, false) != ESP_OK ||
            esp_lcd_panel_disp_on_off(panel, true) != ESP_OK) {
            ESP_LOGW(TAG, "OLED initialization failed; running without display");
            if (panel != nullptr) {
                esp_lcd_panel_del(panel);
            }
            return;
        }

        display_ = new OledDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                   DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        ESP_LOGI(TAG, "OLED initialized at 0x%02X (%dx%d)", address, DISPLAY_WIDTH, DISPLAY_HEIGHT);
    }

public:
    CompactWifiNoLcdBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        InitializeButtons();
        InitializeDisplay();
        InitializeHongpeiTools();
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
        static NoAudioCodecSimplex audio_codec(
            AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT,
            I2S_STD_SLOT_LEFT,
            AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN,
            I2S_STD_SLOT_RIGHT);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
};

DECLARE_BOARD(CompactWifiNoLcdBoard);
