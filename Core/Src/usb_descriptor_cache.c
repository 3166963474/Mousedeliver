#include "usb_descriptor_cache.h"

#include <string.h>

#include "stm32f4xx.h"
#include "tusb.h"
#include "host/hcd.h"
#include "usb_tinyusb.h"

enum {
  MAX_CONFIGURATIONS = 4,
  MAX_STRING_INDICES = 24,
  MAX_LANGUAGES = 8,
  STRING_CAPACITY = 254,
  RAW_DESCRIPTOR_CAPACITY = 12288,
  HID_DESCRIPTOR_SIZE = 9,
  MAX_HID_VARIANTS = 48,
  CAPTURE_TIMEOUT_MS = 1000,
};

typedef enum {
  CAPTURE_EMPTY,
  CAPTURE_DEVICE,
  CAPTURE_CONFIG_HEADER,
  CAPTURE_CONFIG,
  CAPTURE_LANGUAGES,
  CAPTURE_STRING,
  CAPTURE_SELECT_CONFIGURATION,
  CAPTURE_SELECT_ALTERNATE,
  CAPTURE_REPORT,
  CAPTURE_RESTORE_CONFIGURATION,
  CAPTURE_READY,
  CAPTURE_FAILED,
} capture_stage_t;

typedef struct {
  uint16_t offset;
  uint16_t length;
} descriptor_blob_t;

typedef struct {
  usb_hid_interface_t mapping;
  uint8_t config_index;
  uint8_t instance;
  uint8_t alternate;
  uint16_t interface_offset;
  uint16_t report_length;
  descriptor_blob_t report;
} hid_variant_t;

static struct {
  capture_stage_t stage;
  uint8_t address;
  uintptr_t generation;
  bool pending;
  uint32_t started_ms;
  uint16_t used;
  uint8_t config_count;
  uint8_t config_index;
  uint16_t config_length;
  uint8_t device[sizeof(tusb_desc_device_t)];
  descriptor_blob_t configurations[MAX_CONFIGURATIONS];
  uint8_t string_count;
  uint8_t string_index[MAX_STRING_INDICES];
  uint16_t languages[1 + MAX_LANGUAGES];
  uint8_t language_count;
  uint8_t language_slot;
  uint8_t string_slot;
  descriptor_blob_t strings[MAX_LANGUAGES][MAX_STRING_INDICES];
  uint8_t hid_count;
  uint8_t hid_slot;
  uint8_t capture_config;
  uint8_t capture_alt[CFG_TUD_INTERFACE_MAX];
  bool capture_changed;
  uint8_t active_config;
  uint8_t active_alt[CFG_TUD_INTERFACE_MAX];
  hid_variant_t variants[MAX_HID_VARIANTS];
  uint16_t raw[RAW_DESCRIPTOR_CAPACITY / 2];
} cache;

CFG_TUH_MEM_SECTION static CFG_TUH_MEM_ALIGN uint8_t response[CFG_TUH_ENUMERATION_BUFSIZE];

static uint16_t read_le16(const uint8_t *bytes)
{
  return (uint16_t)(bytes[0] | (uint16_t)bytes[1] << 8);
}

static bool add_string_index(uint8_t index)
{
  if (index == 0)
  {
    return true;
  }
  for (uint8_t slot = 0; slot < cache.string_count; slot++)
  {
    if (cache.string_index[slot] == index)
    {
      return true;
    }
  }
  if (cache.string_count == MAX_STRING_INDICES)
  {
    return false;
  }
  cache.string_index[cache.string_count++] = index;
  return true;
}

static const uint8_t *blob_data(descriptor_blob_t blob)
{
  return blob.length == 0 ? NULL : (const uint8_t *)cache.raw + blob.offset;
}

static bool save_blob(descriptor_blob_t *blob, uint16_t length)
{
  uint16_t padded = (uint16_t)((length + 1u) & ~1u);
  if (length == 0 || padded > sizeof(cache.raw) - cache.used)
  {
    return false;
  }
  blob->offset = cache.used;
  blob->length = length;
  memcpy((uint8_t *)cache.raw + cache.used, response, length);
  cache.used += padded;
  return true;
}

static bool parse_configuration(const uint8_t *config)
{
  if (config[0] != sizeof(tusb_desc_configuration_t) ||
      config[1] != TUSB_DESC_CONFIGURATION ||
      read_le16(config + 2) != cache.config_length || config[5] == 0 ||
      !add_string_index(config[6]))
  {
    return false;
  }

  uint16_t offset = sizeof(tusb_desc_configuration_t);
  while (offset < cache.config_length)
  {
    const uint8_t *desc = config + offset;
    uint8_t length = desc[0];
    if (length < 2 || length > cache.config_length - offset)
    {
      return false;
    }
    if (desc[1] == TUSB_DESC_INTERFACE)
    {
      if (length < sizeof(tusb_desc_interface_t) || !add_string_index(desc[8]))
      {
        return false;
      }
    }
    else if (desc[1] == TUSB_DESC_INTERFACE_ASSOCIATION)
    {
      if (length < sizeof(tusb_desc_interface_assoc_t) || !add_string_index(desc[7]))
      {
        return false;
      }
    }
    offset += length;
  }
  return true;
}

// Each HID setting has the layout understood by the TinyUSB HID class.
// An endpoint may be reused by settings of its own interface.
static bool parse_hid_layout(const uint8_t *config)
{
  uint16_t offset = sizeof(tusb_desc_configuration_t);
  uint8_t instances[CFG_TUD_INTERFACE_MAX];
  uint8_t endpoint_owner[32];
  uint8_t interface_count = 0;
  uint8_t first_variant = cache.hid_count;
  memset(instances, UINT8_MAX, sizeof(instances));
  memset(endpoint_owner, UINT8_MAX, sizeof(endpoint_owner));

  while (offset < cache.config_length)
  {
    uint16_t interface_offset = offset;
    const uint8_t *interface = config + offset;
    if (interface[1] == TUSB_DESC_INTERFACE_ASSOCIATION)
    {
      offset += interface[0];
      continue;
    }
    if (interface[1] != TUSB_DESC_INTERFACE || interface[0] != sizeof(tusb_desc_interface_t))
    {
      return false;
    }
    offset += interface[0];
    uint8_t number = interface[2];
    uint8_t alternate = interface[3];
    uint8_t endpoints = interface[4];
    size_t remaining = cache.config_length - offset;
    if (interface[5] != TUSB_CLASS_HID || number >= CFG_TUD_INTERFACE_MAX ||
        number >= CFG_TUH_INTERFACE_MAX || cache.hid_count == MAX_HID_VARIANTS ||
        endpoints == 0 || endpoints > 2 ||
        remaining < HID_DESCRIPTOR_SIZE + endpoints * sizeof(tusb_desc_endpoint_t))
    {
      return false;
    }

    for (uint8_t i = first_variant; i < cache.hid_count; i++)
    {
      const hid_variant_t *variant = &cache.variants[i];
      if (variant->mapping.number == number && variant->alternate == alternate)
      {
        return false;
      }
    }

    if (alternate == 0)
    {
      if (interface_count == CFG_TUD_HID || interface_count == CFG_TUH_HID)
      {
        return false;
      }
      instances[number] = interface_count++;
    }
    else if (instances[number] == UINT8_MAX)
    {
      return false;
    }

    const uint8_t *hid = config + offset;
    uint16_t report_length = read_le16(hid + 7);
    if (hid[0] != HID_DESCRIPTOR_SIZE || hid[1] != HID_DESC_TYPE_HID ||
        hid[5] != 1 || hid[6] != HID_DESC_TYPE_REPORT ||
        report_length == 0 || report_length > sizeof(response))
    {
      return false;
    }
    offset += HID_DESCRIPTOR_SIZE;

    usb_hid_interface_t mapping = {.number = number};
    for (uint8_t i = 0; i < endpoints; i++)
    {
      const uint8_t *endpoint = config + offset;
      if (endpoint[0] != sizeof(tusb_desc_endpoint_t) || endpoint[1] != TUSB_DESC_ENDPOINT)
      {
        return false;
      }
      uint8_t ep_number = tu_edpt_number(endpoint[2]);
      bool in = (endpoint[2] & TUSB_DIR_IN_MASK) != 0;
      uint8_t ep_slot = ep_number + (in ? 16 : 0);
      uint8_t *mapped_ep = in ? &mapping.ep_in : &mapping.ep_out;
      uint16_t max_packet = read_le16(endpoint + 4);
      if ((endpoint[2] & 0x70u) != 0 || ep_number == 0 ||
          ep_number >= USB_OTG_HS_MAX_IN_ENDPOINTS || ep_number >= CFG_TUD_ENDPPOINT_MAX ||
          ep_number >= CFG_TUH_ENDPOINT_MAX || *mapped_ep != 0 ||
          (endpoint_owner[ep_slot] != UINT8_MAX && endpoint_owner[ep_slot] != number) ||
          endpoint[3] != TUSB_XFER_INTERRUPT || max_packet == 0 || max_packet > 64 ||
          endpoint[6] == 0)
      {
        return false;
      }
      endpoint_owner[ep_slot] = number;
      *mapped_ep = endpoint[2];
      offset += endpoint[0];
    }
    if (mapping.ep_in == 0)
    {
      return false;
    }
    cache.variants[cache.hid_count++] = (hid_variant_t){
      .mapping = mapping,
      .config_index = cache.config_index,
      .instance = instances[number],
      .alternate = alternate,
      .interface_offset = cache.configurations[cache.config_index].offset + interface_offset,
      .report_length = report_length,
    };
  }
  return interface_count != 0 && interface_count == config[4];
}

static void capture_failed(const char *reason)
{
  usb_log("[BRIDGE] descriptor capture failed at step %u: %s\r\n",
          (unsigned)cache.stage, reason);
  cache.pending = false;
  cache.stage = CAPTURE_FAILED;
}

static bool valid_string(uint32_t length)
{
  return length >= 2 && length <= STRING_CAPACITY && (length & 1u) == 0 &&
         response[0] == length && response[1] == TUSB_DESC_STRING;
}

static void finish_capture(void)
{
  cache.stage = CAPTURE_READY;
  usb_log("[BRIDGE] cached %04X:%04X configurations=%u hid=%u strings=%u lang=%u ep0=%u\r\n",
          (unsigned)read_le16(cache.device + 8), (unsigned)read_le16(cache.device + 10),
          (unsigned)cache.config_count, (unsigned)cache.hid_count,
          (unsigned)cache.string_count, (unsigned)cache.language_count, (unsigned)cache.device[7]);
}

static void next_report(void)
{
  if (cache.hid_slot == cache.hid_count)
  {
    if (cache.capture_changed)
    {
      cache.stage = CAPTURE_RESTORE_CONFIGURATION;
    }
    else
    {
      finish_capture();
    }
    return;
  }

  const hid_variant_t *variant = &cache.variants[cache.hid_slot];
  if (cache.capture_config != variant->config_index)
  {
    cache.stage = CAPTURE_SELECT_CONFIGURATION;
  }
  else if (cache.capture_alt[variant->mapping.number] != variant->alternate)
  {
    cache.stage = CAPTURE_SELECT_ALTERNATE;
  }
  else
  {
    cache.stage = CAPTURE_REPORT;
  }
}

static void capture_complete(tuh_xfer_t *xfer)
{
  if (!cache.pending || xfer->user_data != cache.generation || xfer->daddr != cache.address)
  {
    return;
  }
  cache.pending = false;
  uint32_t length = xfer->actual_len;
  if (xfer->result != XFER_RESULT_SUCCESS)
  {
    capture_failed("downstream control transfer failed");
    return;
  }

  switch (cache.stage)
  {
    case CAPTURE_DEVICE:
      if (length != sizeof(cache.device) || response[0] != length ||
          response[1] != TUSB_DESC_DEVICE ||
          (response[7] != 8 && response[7] != 16 && response[7] != 32 && response[7] != 64) ||
          response[17] == 0 || response[17] > MAX_CONFIGURATIONS)
      {
        capture_failed("unsupported Device descriptor");
        return;
      }
      memcpy(cache.device, response, length);
      cache.config_count = response[17];
      add_string_index(response[14]);
      add_string_index(response[15]);
      add_string_index(response[16]);
      cache.stage = CAPTURE_CONFIG_HEADER;
      break;

    case CAPTURE_CONFIG_HEADER:
      if (length != sizeof(tusb_desc_configuration_t) ||
          response[0] != length || response[1] != TUSB_DESC_CONFIGURATION)
      {
        capture_failed("invalid Configuration header");
        return;
      }
      cache.config_length = read_le16(response + 2);
      if (cache.config_length < length || cache.config_length > sizeof(response))
      {
        capture_failed("unsupported Configuration length");
        return;
      }
      cache.stage = CAPTURE_CONFIG;
      break;

    case CAPTURE_CONFIG:
      if (length != cache.config_length)
      {
        capture_failed("truncated Configuration");
        return;
      }
      if (!parse_configuration(response))
      {
        capture_failed("malformed Configuration tree or too many referenced strings");
        return;
      }
      if (!save_blob(&cache.configurations[cache.config_index], (uint16_t)length))
      {
        capture_failed("Configuration cache full");
        return;
      }
      if (!parse_hid_layout(response))
      {
        capture_failed("unsupported HID interface or endpoint layout");
        return;
      }
      for (uint8_t config = 0; config < cache.config_index; config++)
      {
        if (blob_data(cache.configurations[config])[5] == response[5])
        {
          capture_failed("duplicate bConfigurationValue");
          return;
        }
      }
      if (++cache.config_index < cache.config_count)
      {
        cache.stage = CAPTURE_CONFIG_HEADER;
      }
      else if (cache.string_count != 0)
      {
        cache.stage = CAPTURE_LANGUAGES;
      }
      else
      {
        next_report();
      }
      break;

    case CAPTURE_LANGUAGES:
      if (!valid_string(length) || length < 4 || length > sizeof(cache.languages))
      {
        capture_failed("unsupported string language list");
        return;
      }
      memcpy(cache.languages, response, length);
      cache.language_count = (uint8_t)(length / 2u - 1u);
      cache.stage = CAPTURE_STRING;
      break;

    case CAPTURE_STRING:
      if (!valid_string(length))
      {
        capture_failed("invalid String descriptor");
        return;
      }
      if (!save_blob(&cache.strings[cache.language_slot][cache.string_slot], (uint16_t)length))
      {
        capture_failed("String cache full");
        return;
      }
      if (++cache.string_slot == cache.string_count)
      {
        cache.string_slot = 0;
        if (++cache.language_slot == cache.language_count)
        {
          if (cache.hid_count != 0)
          {
            cache.stage = CAPTURE_REPORT;
          }
          else
          {
            finish_capture();
          }
        }
      }
      break;

    case CAPTURE_SELECT_CONFIGURATION:
      cache.capture_changed = true;
      cache.capture_config = cache.variants[cache.hid_slot].config_index;
      memset(cache.capture_alt, 0, sizeof(cache.capture_alt));
      next_report();
      break;

    case CAPTURE_SELECT_ALTERNATE:
    {
      const hid_variant_t *variant = &cache.variants[cache.hid_slot];
      cache.capture_changed = true;
      cache.capture_alt[variant->mapping.number] = variant->alternate;
      next_report();
      break;
    }

    case CAPTURE_REPORT:
    {
      hid_variant_t *variant = &cache.variants[cache.hid_slot];
      if (length != variant->report_length)
      {
        capture_failed("truncated HID Report descriptor");
        return;
      }
      if (!save_blob(&variant->report, (uint16_t)length))
      {
        capture_failed("HID Report cache full");
        return;
      }
      usb_log("[BRIDGE] captured Report cfg=%u if=%u alt=%u bytes=%u\r\n",
              (unsigned)blob_data(cache.configurations[variant->config_index])[5],
              (unsigned)variant->mapping.number, (unsigned)variant->alternate, (unsigned)length);
      cache.hid_slot++;
      next_report();
      break;
    }

    case CAPTURE_RESTORE_CONFIGURATION:
      finish_capture();
      break;

    default:
      capture_failed("unexpected descriptor response");
      break;
  }
}

void usb_descriptor_cache_mount(uint8_t address)
{
  cache.address = address;
  cache.generation++;
  cache.pending = false;
  cache.used = 0;
  cache.config_index = 0;
  cache.config_count = 0;
  cache.string_count = 0;
  cache.language_count = 0;
  cache.language_slot = 0;
  cache.string_slot = 0;
  cache.hid_count = 0;
  cache.hid_slot = 0;
  cache.capture_config = 0;
  memset(cache.capture_alt, 0, sizeof(cache.capture_alt));
  cache.capture_changed = false;
  cache.active_config = UINT8_MAX;
  memset(cache.active_alt, 0, sizeof(cache.active_alt));
  cache.stage = CAPTURE_DEVICE;
  if (tuh_speed_get(address) != TUSB_SPEED_FULL)
  {
    capture_failed("the upstream Device uses full speed");
  }
}

void usb_descriptor_cache_unmount(uint8_t address)
{
  if (cache.address == address)
  {
    cache.address = 0;
    cache.generation++;
    cache.pending = false;
    cache.stage = CAPTURE_EMPTY;
  }
}

bool usb_descriptor_cache_ready(void)
{
  return cache.stage == CAPTURE_READY;
}

static const hid_variant_t *active_variant(uint8_t instance)
{
  if (usb_descriptor_cache_ready())
  {
    for (uint8_t i = 0; i < cache.hid_count; i++)
    {
      const hid_variant_t *variant = &cache.variants[i];
      if (variant->config_index == cache.active_config && variant->instance == instance &&
          variant->alternate == cache.active_alt[variant->mapping.number])
      {
        return variant;
      }
    }
  }
  return NULL;
}

const usb_hid_interface_t *usb_descriptor_cache_hid_interface(uint8_t instance)
{
  const hid_variant_t *variant = active_variant(instance);
  return variant != NULL ? &variant->mapping : NULL;
}

static uint8_t configuration_index(uint8_t value)
{
  if (usb_descriptor_cache_ready())
  {
    for (uint8_t i = 0; i < cache.config_count; i++)
    {
      if (blob_data(cache.configurations[i])[5] == value)
      {
        return i;
      }
    }
  }
  return UINT8_MAX;
}

const uint8_t *usb_descriptor_cache_configuration(uint8_t value)
{
  uint8_t index = configuration_index(value);
  return index != UINT8_MAX ? blob_data(cache.configurations[index]) : NULL;
}

const uint8_t *usb_descriptor_cache_alternate(uint8_t interface_number, uint8_t alternate)
{
  for (uint8_t i = 0; i < cache.hid_count; i++)
  {
    const hid_variant_t *variant = &cache.variants[i];
    if (variant->config_index == cache.active_config && variant->mapping.number == interface_number &&
        variant->alternate == alternate)
    {
      return (const uint8_t *)cache.raw + variant->interface_offset;
    }
  }
  return NULL;
}

void usb_descriptor_cache_activate_configuration(uint8_t value)
{
  cache.active_config = configuration_index(value);
  memset(cache.active_alt, 0, sizeof(cache.active_alt));
}

void usb_descriptor_cache_activate_alternate(uint8_t interface_number, uint8_t alternate)
{
  if (interface_number < CFG_TUD_INTERFACE_MAX)
  {
    cache.active_alt[interface_number] = alternate;
  }
}

void usb_descriptor_cache_task(void)
{
  if (cache.pending)
  {
    if (tusb_time_millis_api() - cache.started_ms >= CAPTURE_TIMEOUT_MS)
    {
      capture_failed("downstream control transfer timed out");
    }
    return;
  }

  uint8_t address = cache.address;
  uintptr_t generation = cache.generation;
  bool submitted;
  switch (cache.stage)
  {
    case CAPTURE_DEVICE:
      submitted = tuh_descriptor_get_device(address, response, sizeof(cache.device),
                                            capture_complete, generation);
      break;
    case CAPTURE_CONFIG_HEADER:
      submitted = tuh_descriptor_get_configuration(address, cache.config_index, response,
                                                   sizeof(tusb_desc_configuration_t),
                                                   capture_complete, generation);
      break;
    case CAPTURE_CONFIG:
      submitted = tuh_descriptor_get_configuration(address, cache.config_index, response, cache.config_length,
                                                   capture_complete, generation);
      break;
    case CAPTURE_LANGUAGES:
      submitted = tuh_descriptor_get_string_langid(address, response, STRING_CAPACITY,
                                                   capture_complete, generation);
      break;
    case CAPTURE_STRING:
      submitted = tuh_descriptor_get_string(address, cache.string_index[cache.string_slot],
                                            cache.languages[1 + cache.language_slot], response,
                                            STRING_CAPACITY, capture_complete, generation);
      break;
    case CAPTURE_SELECT_CONFIGURATION:
      submitted = tuh_configuration_set(address, blob_data(cache.configurations[cache.variants[cache.hid_slot].config_index])[5],
                                        capture_complete, generation);
      break;
    case CAPTURE_SELECT_ALTERNATE:
      submitted = tuh_interface_set(address, cache.variants[cache.hid_slot].mapping.number,
                                    cache.variants[cache.hid_slot].alternate, capture_complete, generation);
      break;
    case CAPTURE_REPORT:
      submitted = tuh_descriptor_get_hid_report(address, cache.variants[cache.hid_slot].mapping.number,
                                                HID_DESC_TYPE_REPORT, 0, response,
                                                cache.variants[cache.hid_slot].report_length,
                                                capture_complete, generation);
      break;
    case CAPTURE_RESTORE_CONFIGURATION:
      submitted = tuh_configuration_set(address, blob_data(cache.configurations[0])[5], capture_complete, generation);
      break;
    default:
      return;
  }

  if (!submitted)
  {
    capture_failed("could not submit downstream control transfer");
    return;
  }
  cache.pending = true;
  cache.started_ms = tusb_time_millis_api();
}

uint8_t const *tud_descriptor_device_cb(void)
{
  return usb_descriptor_cache_ready() ? cache.device : NULL;
}

uint8_t tud_endpoint0_size_cb(void)
{
  return usb_descriptor_cache_ready() ? cache.device[7] : CFG_TUD_ENDPOINT0_SIZE;
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index)
{
  return cache.stage == CAPTURE_READY && index < cache.config_count
         ? blob_data(cache.configurations[index]) : NULL;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
  if (!usb_descriptor_cache_ready() || cache.language_count == 0)
  {
    return NULL;
  }
  if (index == 0)
  {
    return cache.languages;
  }

  for (uint8_t language = 0; language < cache.language_count; language++)
  {
    if (cache.languages[1 + language] == langid)
    {
      for (uint8_t slot = 0; slot < cache.string_count; slot++)
      {
        if (cache.string_index[slot] == index)
        {
          return (const uint16_t *)blob_data(cache.strings[language][slot]);
        }
      }
      break;
    }
  }
  return NULL;
}

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
  const hid_variant_t *variant = active_variant(instance);
  return variant != NULL ? blob_data(variant->report) : NULL;
}
