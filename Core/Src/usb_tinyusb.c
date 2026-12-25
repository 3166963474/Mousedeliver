#include "usb_tinyusb.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "main.h"
#include "tusb.h"
#include "usb_descriptor_cache.h"
#include "usb_hid_bridge.h"
#include "usart.h"

enum {
  UPSTREAM_RECONNECT_DELAY_MS = 200,
  UART_LOG_CAPACITY = 2048,
};

static uint32_t upstream_detached_at;

static uint8_t uart_log_queue[UART_LOG_CAPACITY];
static tu_fifo_t uart_log_fifo = TU_FIFO_INIT(uart_log_queue, UART_LOG_CAPACITY, false);
static uint8_t uart_log_dma_buffer[256];
static uint32_t uart_log_drops;

static const tusb_rhport_init_t upstream_device = {
  .role = TUSB_ROLE_DEVICE,
  .speed = TUSB_SPEED_FULL,
};

static void usb_log_task(void)
{
  if (huart1.gState != HAL_UART_STATE_READY)
  {
    return;
  }

  uint16_t count = tu_fifo_peek_n(&uart_log_fifo, uart_log_dma_buffer, sizeof(uart_log_dma_buffer));
  if (count != 0 && HAL_UART_Transmit_DMA(&huart1, uart_log_dma_buffer, count) == HAL_OK)
  {
    tu_fifo_advance_read_pointer(&uart_log_fifo, count);
  }
}

// The main task owns the FIFO. DMA reads only from uart_log_dma_buffer.
void usb_log(const char *format, ...)
{
  char line[160];
  va_list args;
  va_start(args, format);
  int length = vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  if (length > 0)
  {
    uint16_t count = (uint16_t)((size_t)length < sizeof(line) ? length : sizeof(line) - 1);
    if (tu_fifo_remaining(&uart_log_fifo) >= count)
    {
      tu_fifo_write_n(&uart_log_fifo, line, count);
      usb_log_task();
    }
    else
    {
      uart_log_drops++;
    }
  }
}

bool usb_tinyusb_init(void)
{
  // The existing USART1 TX DMA runs below both USB controllers' IRQs.
  HAL_NVIC_SetPriority(USART1_IRQn, 6, 0);
  HAL_NVIC_SetPriority(DMA2_Stream7_IRQn, 6, 0);
  usb_log("[USB] init FS Host and HS Device, UART log DMA\r\n");
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  DWT->CYCCNT = 0;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
  if ((DWT->CTRL & DWT_CTRL_NOCYCCNT_Msk) == 0 &&
      (DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0)
  {
    usb_hid_bridge_latency_init(SystemCoreClock);
  }
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();

  GPIO_InitTypeDef data_pins = {
    .Pin = GPIO_PIN_11 | GPIO_PIN_12,
    .Mode = GPIO_MODE_AF_PP,
    .Pull = GPIO_NOPULL,
    .Speed = GPIO_SPEED_FREQ_VERY_HIGH,
    .Alternate = GPIO_AF10_OTG_FS,
  };
  HAL_GPIO_Init(GPIOA, &data_pins);

  data_pins.Pin = GPIO_PIN_14 | GPIO_PIN_15;
  data_pins.Alternate = GPIO_AF12_OTG_HS_FS;
  HAL_GPIO_Init(GPIOB, &data_pins);

  __HAL_RCC_USB_OTG_FS_CLK_ENABLE();
  __HAL_RCC_USB_OTG_HS_CLK_ENABLE();
  HAL_NVIC_SetPriority(OTG_FS_IRQn, 5, 0);
  HAL_NVIC_SetPriority(OTG_HS_IRQn, 5, 0);

  const tusb_rhport_init_t host = {
    .role = TUSB_ROLE_HOST,
    .speed = TUSB_SPEED_FULL,
  };
  if (!tusb_init(TUH_OPT_RHPORT, &host))
  {
    usb_log("[USB] init failed\r\n");
    return false;
  }
  usb_log("[USB] FS Host ready, HS Device waiting for descriptors and PC VBUS\r\n");
  return true;
}

static void upstream_task(bool vbus_present)
{
  bool descriptors_ready = usb_descriptor_cache_ready();
  bool reconnect = usb_hid_bridge_take_reconnect();
  if (!vbus_present || !descriptors_ready || reconnect)
  {
    if (tud_inited())
    {
      usb_log("[DEVICE] detaching: %s\r\n",
              reconnect ? "control state changed" : (vbus_present ? "downstream device removed" : "PC VBUS low"));
      // Software VBUS sensing must also clear the old USB address and configuration.
      if (!tusb_deinit(TUD_OPT_RHPORT))
      {
        usb_log("[DEVICE] deinit failed\r\n");
        Error_Handler();
      }
      upstream_detached_at = HAL_GetTick();
    }
    return;
  }

  if (!tud_inited())
  {
    if (HAL_GetTick() - upstream_detached_at < UPSTREAM_RECONNECT_DELAY_MS)
    {
      return;
    }
    usb_log("[DEVICE] attaching with downstream descriptors\r\n");
    if (!tusb_init(TUD_OPT_RHPORT, &upstream_device) || !tud_connect())
    {
      usb_log("[DEVICE] init failed\r\n");
      Error_Handler();
    }
  }
  tud_task();
}

void usb_tinyusb_task(bool upstream_vbus)
{
  tuh_task();
  upstream_task(upstream_vbus);
  usb_descriptor_cache_task();
  usb_hid_bridge_task();
  usb_log_task();
}

uint32_t tusb_time_millis_api(void)
{
  return HAL_GetTick();
}

void usb_tinyusb_host_in_complete(uint8_t epnum)
{
  usb_hid_bridge_rx_stamp(epnum, DWT->CYCCNT);
}

void usb_tinyusb_device_in_complete(uint8_t epnum)
{
  uint32_t cycles = DWT->CYCCNT;
  usb_hid_bridge_tx_stamp(epnum, cycles, HAL_GetTick());
}

void OTG_FS_IRQHandler(void)
{
  tusb_int_handler(TUH_OPT_RHPORT, true);
}

void OTG_HS_IRQHandler(void)
{
  tusb_int_handler(TUD_OPT_RHPORT, true);
}

void tuh_mount_cb(uint8_t address)
{
  uint16_t vid;
  uint16_t pid;
  tuh_vid_pid_get(address, &vid, &pid);
  const char *speed = tuh_speed_get(address) == TUSB_SPEED_LOW ? "low" : "full";
  usb_log("[HOST] mounted %04X:%04X addr=%u speed=%s\r\n",
          (unsigned)vid, (unsigned)pid, (unsigned)address, speed);
  usb_descriptor_cache_mount(address);
  usb_hid_bridge_host_mount(address);
}

void tuh_umount_cb(uint8_t address)
{
  usb_hid_bridge_host_unmount(address);
  usb_descriptor_cache_unmount(address);
  usb_log("[HOST] unmounted addr=%u\r\n", (unsigned)address);
}

void tuh_hid_mount_cb(uint8_t address, uint8_t instance,
                      const uint8_t *report_desc, uint16_t desc_len)
{
  tuh_itf_info_t interface;
  if (!tuh_hid_itf_get_info(address, instance, &interface))
  {
    return;
  }

  usb_log("[HID] addr=%u if=%u protocol=%u report_desc=%u\r\n",
          (unsigned)address, (unsigned)interface.desc.bInterfaceNumber,
          (unsigned)interface.desc.bInterfaceProtocol, (unsigned)(report_desc ? desc_len : 0));
}
