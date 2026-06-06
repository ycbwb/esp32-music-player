#include "sd_card.h"

#include <stdbool.h>

#include "board_pins.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

#define SD_CARD_HOST SPI3_HOST
#define SD_CARD_MAX_FREQ_KHZ 10000

static const char *TAG = "sd_card";
static bool s_mounted;
static sdmmc_card_t *s_card;

bool sd_card_is_mounted(void)
{
    return s_mounted;
}

esp_err_t sd_card_mount(void)
{
    if (s_mounted) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initialize SD card on SPI3: CLK=%d MOSI=%d MISO=%d CS=%d",
             BOARD_SD_CLK_GPIO,
             BOARD_SD_MOSI_GPIO,
             BOARD_SD_MISO_GPIO,
             BOARD_SD_CS_GPIO);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_CARD_HOST;
    host.max_freq_khz = SD_CARD_MAX_FREQ_KHZ;

    const spi_bus_config_t bus_cfg = {
        .mosi_io_num = BOARD_SD_MOSI_GPIO,
        .miso_io_num = BOARD_SD_MISO_GPIO,
        .sclk_io_num = BOARD_SD_CLK_GPIO,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = 4096,
    };

    esp_err_t ret = spi_bus_initialize(host.slot, &bus_cfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "SD SPI bus init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.host_id = host.slot;
    slot_config.gpio_cs = BOARD_SD_CS_GPIO;

    const esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };

    ret = esp_vfs_fat_sdspi_mount(SD_CARD_MOUNT_POINT, &host, &slot_config, &mount_config, &s_card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD card mount failed: %s", esp_err_to_name(ret));
        return ret;
    }

    s_mounted = true;
    sdmmc_card_print_info(stdout, s_card);
    return ESP_OK;
}
