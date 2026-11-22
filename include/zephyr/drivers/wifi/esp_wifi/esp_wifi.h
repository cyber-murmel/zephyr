/*
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ESP32 Wi-Fi driver stop path.
 * @ingroup esp_wifi_driver
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ESP_WIFI_H_
#define ZEPHYR_INCLUDE_DRIVERS_ESP_WIFI_H_

#include <zephyr/device.h>

/**
 * @brief ESP32 Wi-Fi driver.
 * @defgroup esp_wifi_driver ESP32 Wi-Fi driver
 * @ingroup wifi_mgmt
 * @{
 */

/**
 * @brief Stop the Wi-Fi driver and release what its initialization took.
 *
 * Disconnects, cancels the driver's delayable work, takes the interface down, stops and
 * deinitializes the Wi-Fi library (which deinitializes the supplicant and ends its tasks),
 * ends the driver's event thread and removes its network management callback. The interface
 * and the library are not usable afterwards: the driver cannot be started again in the same
 * image, only by loading it anew (a loadable extension).
 *
 * Must not be called from the driver's event thread or while the mesh stack runs.
 *
 * @param dev The Wi-Fi device.
 *
 * @retval 0 on success.
 * @retval -EBUSY if the mesh stack is active.
 * @retval -EALREADY if the driver was shut down already.
 * @retval -ETIMEDOUT if the station did not stop or the event thread did not end in time.
 * @retval -EIO if the library refused to deinitialize; nothing else was torn down.
 */
int esp32_wifi_shutdown(const struct device *dev);

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_ESP_WIFI_H_ */
