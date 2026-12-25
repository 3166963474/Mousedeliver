#include "usb_hid_bridge.h"

#include <string.h>

#include "tusb.h"
#include "device/usbd_pvt.h"
#include "host/usbh_pvt.h"
#include "usb_descriptor_cache.h"
#include "usb_tinyusb.h"

enum {
  REPORT_QUEUE_DEPTH = 8,
  REPORT_CAPACITY = 64,
  CONTROL_TIMEOUT_MS = 400,
  RATE_SAMPLE_MS = 1000,
  ALL_ROUTES = (1u << CFG_TUD_HID) - 1u,
  USB_ENDPOINT_COUNT = 16,
  LATENCY_BUCKET_US = 25,
  LATENCY_BUCKET_COUNT = 101,
  LATENCY_MAX_AGE_MS = 10000,
  LATENCY_TRACE_WINDOW_MS = 10,
};

typedef struct {
  uint32_t rx_cycles;
  uint32_t rx_ms;
  bool timed;
  uint8_t length;
  uint8_t data[REPORT_CAPACITY];
} report_t;

typedef struct {
  report_t reports[REPORT_QUEUE_DEPTH];
  uint8_t head;
  uint8_t count;
  uint8_t peak;
  bool sending;
  uint32_t received;
  uint32_t sent;
  uint32_t errors;
} report_queue_t;

typedef struct {
  uint32_t cycles;
  uint32_t completed_ms;
  bool present;
} irq_stamp_t;

typedef struct {
  uint64_t sum;
  uint32_t min;
  uint32_t max;
  uint32_t count;
  uint32_t skipped;
} latency_window_t;

typedef struct {
  latency_window_t window;
  uint32_t histogram[LATENCY_BUCKET_COUNT];
} latency_stats_t;

typedef struct {
  usb_hid_interface_t interface;
  uint8_t host_instance;
  bool enabled;
  bool discard_next_input;
  report_queue_t input;
  report_queue_t output;
  latency_stats_t latency;
} hid_route_t;

typedef enum {
  CONTROL_IDLE,
  CONTROL_RECEIVE,
  CONTROL_SUBMIT,
  CONTROL_WAIT,
} control_state_t;

typedef enum {
  CONTROL_HID_CLASS,
  CONTROL_CONFIGURATION,
  CONTROL_GET_INTERFACE,
  CONTROL_SET_INTERFACE,
} control_kind_t;

static uint8_t host_address;
static hid_route_t routes[CFG_TUD_HID];
static uint32_t last_sample;
static uint32_t service_pending;
static uint32_t retry_pending;
static uint32_t last_retry;
static bool reconnect_requested;
static volatile irq_stamp_t rx_stamp[USB_ENDPOINT_COUNT];
static volatile irq_stamp_t tx_stamp[USB_ENDPOINT_COUNT];
static uint32_t cycles_per_us;
static struct {
  uint8_t instance;
  uint32_t end_ms;
  latency_window_t window;
} latency_trace = {.instance = UINT8_MAX};

// The two controllers own different buffers. A superseding SETUP can replace the
// upstream request while the previous downstream transfer still owns its buffer.
static struct {
  control_state_t state;
  control_kind_t kind;
  tusb_control_request_t request;
  uint32_t token;
  uint32_t started;
  uint32_t paused_routes;
  uint8_t instance;
  uint8_t payload[CFG_TUD_HID_EP_BUFSIZE];
} pc_control;

static struct {
  bool pending;
  bool completed;
  bool cancel_requested;
  uint32_t started;
  uint32_t token;
  uint32_t paused_routes;
  xfer_result_t result;
  uint16_t length;
  CFG_TUH_MEM_ALIGN uint8_t payload[CFG_TUD_HID_EP_BUFSIZE];
} host_control;

static bool routes_ready(void)
{
  return host_address != 0 && usb_descriptor_cache_ready() && tud_mounted();
}

static bool route_paused(uint8_t instance)
{
  uint32_t pending = host_control.pending ? host_control.paused_routes : 0;
  uint32_t active = pc_control.state != CONTROL_IDLE ? pc_control.paused_routes : 0;
  return reconnect_requested || ((pending | active) & TU_BIT(instance)) != 0;
}

static void end_control(void)
{
  service_pending |= pc_control.paused_routes;
  pc_control.paused_routes = 0;
  pc_control.state = CONTROL_IDLE;
}

static bool changes_layout(void)
{
  return pc_control.kind == CONTROL_CONFIGURATION || pc_control.kind == CONTROL_SET_INTERFACE;
}

static uint8_t route_by_interface(uint8_t number)
{
  for (uint8_t instance = 0; instance < CFG_TUD_HID; instance++)
  {
    if (routes[instance].enabled && routes[instance].interface.number == number)
    {
      return instance;
    }
  }
  return UINT8_MAX;
}

static uint8_t route_by_host(uint8_t address, uint8_t host_instance)
{
  if (address == host_address)
  {
    for (uint8_t instance = 0; instance < CFG_TUD_HID; instance++)
    {
      if (routes[instance].enabled && routes[instance].host_instance == host_instance)
      {
        return instance;
      }
    }
  }
  return UINT8_MAX;
}

static report_t *enqueue(report_queue_t *queue, const uint8_t *bytes, uint16_t length)
{
  if (queue->count == REPORT_QUEUE_DEPTH || length > REPORT_CAPACITY)
  {
    queue->errors++;
    return NULL;
  }

  uint8_t slot = (uint8_t)((queue->head + queue->count) % REPORT_QUEUE_DEPTH);
  report_t *report = &queue->reports[slot];
  report->timed = false;
  report->length = (uint8_t)length;
  memcpy(report->data, bytes, length);
  queue->received++;
  queue->count++;
  if (queue->count > queue->peak)
  {
    queue->peak = queue->count;
  }
  return report;
}

void usb_hid_bridge_latency_init(uint32_t clock_hz)
{
  if (clock_hz != 0 && clock_hz % 1000000u == 0)
  {
    cycles_per_us = clock_hz / 1000000u;
    usb_log("[LAT] clock_hz=%lu bucket_us=%u\r\n", (unsigned long)clock_hz, LATENCY_BUCKET_US);
  }
}

void usb_hid_bridge_rx_stamp(uint8_t epnum, uint32_t cycles)
{
  rx_stamp[epnum].cycles = cycles;
  rx_stamp[epnum].present = true;
}

void usb_hid_bridge_tx_stamp(uint8_t epnum, uint32_t cycles, uint32_t completed_ms)
{
  tx_stamp[epnum].cycles = cycles;
  tx_stamp[epnum].completed_ms = completed_ms;
  tx_stamp[epnum].present = true;
}

static void latency_add(latency_window_t *window, uint32_t cycles)
{
  if (window->count == 0 || cycles < window->min)
  {
    window->min = cycles;
  }
  if (cycles > window->max)
  {
    window->max = cycles;
  }
  window->sum += cycles;
  window->count++;
}

// Stream one mouse interface so the fixed-rate trace fits comfortably at 115200 baud.
static void select_latency_trace(void)
{
  uint8_t selected = UINT8_MAX;
  for (uint8_t instance = 0; cycles_per_us != 0 && instance < CFG_TUD_HID; instance++)
  {
    if (routes[instance].enabled && tud_hid_n_interface_protocol(instance) == HID_ITF_PROTOCOL_MOUSE)
    {
      selected = instance;
      break;
    }
  }
  if (selected != latency_trace.instance)
  {
    latency_trace.instance = selected;
    latency_trace.end_ms = tusb_time_millis_api() + LATENCY_TRACE_WINDOW_MS;
    latency_trace.window = (latency_window_t){0};
  }
}

static void advance_latency_trace(uint32_t now)
{
  if (latency_trace.instance == UINT8_MAX || (int32_t)(now - latency_trace.end_ms) < 0)
  {
    return;
  }

  const latency_window_t *window = &latency_trace.window;
  usb_log("LAT100,%lu,%u,%lu,%lu,%llu,%lu,%lu,%lu\r\n",
          (unsigned long)latency_trace.end_ms, (unsigned)routes[latency_trace.instance].interface.number,
          (unsigned long)cycles_per_us, (unsigned long)window->count, (unsigned long long)window->sum,
          (unsigned long)window->min, (unsigned long)window->max, (unsigned long)window->skipped);
  latency_trace.window = (latency_window_t){0};
  // Skip overdue windows in constant time. The collector marks any gap using the board ticks.
  uint32_t overdue = (now - latency_trace.end_ms) / LATENCY_TRACE_WINDOW_MS;
  latency_trace.end_ms += (overdue + 1) * LATENCY_TRACE_WINDOW_MS;
}

static void measure_latency(uint8_t instance, uint16_t length)
{
  hid_route_t *route = &routes[instance];
  const report_queue_t *queue = &route->input;
  if (cycles_per_us == 0 || !queue->sending || queue->reports[queue->head].length != length)
  {
    return;
  }

  const report_t *report = &queue->reports[queue->head];
  const volatile irq_stamp_t *stamp = &tx_stamp[tu_edpt_number(route->interface.ep_in)];
  latency_stats_t *stats = &route->latency;
  bool stamping_trace = instance == latency_trace.instance;
  bool stamped = stamp->present;
  uint32_t completed_ms = stamped ? stamp->completed_ms : tusb_time_millis_api();
  if (stamping_trace)
  {
    advance_latency_trace(completed_ms);
  }
  if (!report->timed || !stamped || completed_ms - report->rx_ms >= LATENCY_MAX_AGE_MS)
  {
    stats->window.skipped++;
    if (stamping_trace)
    {
      latency_trace.window.skipped++;
    }
    return;
  }

  // CYCCNT is shared by both controllers. Unsigned subtraction handles a counter rollover.
  uint32_t cycles = stamp->cycles - report->rx_cycles;
  latency_add(&stats->window, cycles);
  if (stamping_trace)
  {
    latency_add(&latency_trace.window, cycles);
  }
  uint32_t bucket = cycles / (cycles_per_us * LATENCY_BUCKET_US);
  stats->histogram[tu_min32(bucket, LATENCY_BUCKET_COUNT - 1)]++;
}

static uint32_t percentile_upper_us(const latency_stats_t *stats, uint32_t percentile)
{
  uint32_t rank = (stats->window.count * percentile + 99u) / 100u;
  uint32_t seen = 0;
  for (uint32_t bucket = 0; bucket + 1 < LATENCY_BUCKET_COUNT; bucket++)
  {
    seen += stats->histogram[bucket];
    if (seen >= rank)
    {
      return (bucket + 1) * LATENCY_BUCKET_US;
    }
  }
  return (stats->window.max + cycles_per_us - 1) / cycles_per_us;
}

static void log_latency(hid_route_t *route)
{
  latency_stats_t *stats = &route->latency;
  const latency_window_t *window = &stats->window;
  if (window->count)
  {
    usb_log("[LAT] if=%u n=%lu sum_cyc=%llu min_cyc=%lu max_cyc=%lu p50_le_us=%lu p95_le_us=%lu p99_le_us=%lu skip=%lu\r\n",
            (unsigned)route->interface.number, (unsigned long)window->count, (unsigned long long)window->sum,
            (unsigned long)window->min, (unsigned long)window->max,
            (unsigned long)percentile_upper_us(stats, 50), (unsigned long)percentile_upper_us(stats, 95),
            (unsigned long)percentile_upper_us(stats, 99), (unsigned long)window->skipped);
  }
  else if (window->skipped)
  {
    usb_log("[LAT] if=%u n=0 skip=%lu\r\n", (unsigned)route->interface.number, (unsigned long)window->skipped);
  }
  memset(stats, 0, sizeof(*stats));
}

static void complete_report(report_queue_t *queue, bool success, uint16_t actual_length)
{
  if (!queue->sending)
  {
    return;
  }
  if (success && actual_length == queue->reports[queue->head].length)
  {
    queue->sent++;
  }
  else
  {
    queue->errors++;
  }
  queue->head = (uint8_t)((queue->head + 1) % REPORT_QUEUE_DEPTH);
  queue->count--;
  queue->sending = false;
}

static void service_route(uint8_t instance)
{
  hid_route_t *route = &routes[instance];
  if (!route->enabled || route_paused(instance))
  {
    return;
  }

  report_queue_t *input = &route->input;
  // The just-received bytes are already in the queue. Arm the next Host
  // poll before spending time copying and submitting the Device packet.
  if (input->count < REPORT_QUEUE_DEPTH && tuh_hid_receive_ready(host_address, route->host_instance))
  {
    rx_stamp[tu_edpt_number(route->interface.ep_in)].present = false;
    if (!tuh_hid_receive_report(host_address, route->host_instance))
    {
      retry_pending |= TU_BIT(instance);
    }
  }
  if (!input->sending && input->count != 0 && tud_hid_n_ready(instance))
  {
    const report_t *report = &input->reports[input->head];
    tx_stamp[tu_edpt_number(route->interface.ep_in)].present = false;
    input->sending = tud_hid_n_report(instance, 0, report->data, report->length);
    if (!input->sending)
    {
      retry_pending |= TU_BIT(instance);
    }
  }
  if (route->interface.ep_out == 0)
  {
    return;
  }

  report_queue_t *output = &route->output;
  if (!output->sending && output->count != 0 && tuh_hid_send_ready(host_address, route->host_instance))
  {
    const report_t *report = &output->reports[output->head];
    output->sending = tuh_hid_send_report(host_address, route->host_instance, 0,
                                         report->data, report->length);
    if (!output->sending)
    {
      retry_pending |= TU_BIT(instance);
    }
  }
  if (output->count < REPORT_QUEUE_DEPTH)
  {
    tud_hid_n_receive(instance);
  }
}

static bool valid_hid_request(const tusb_control_request_t *request, uint8_t instance)
{
  bool in = request->bmRequestType_bit.direction == TUSB_DIR_IN;
  bool boot_interface = tud_hid_n_interface_protocol(instance) != HID_ITF_PROTOCOL_NONE;
  uint8_t report_type = tu_u16_high(request->wValue);
  switch (request->bRequest)
  {
    case HID_REQ_CONTROL_GET_REPORT:
    case HID_REQ_CONTROL_SET_REPORT:
      return in == (request->bRequest == HID_REQ_CONTROL_GET_REPORT) &&
             report_type >= HID_REPORT_TYPE_INPUT && report_type <= HID_REPORT_TYPE_FEATURE &&
             request->wLength != 0 && request->wLength <= sizeof(pc_control.payload);
    case HID_REQ_CONTROL_GET_IDLE:
      return in && report_type == 0 && request->wLength == 1;
    case HID_REQ_CONTROL_SET_IDLE:
      return !in && request->wLength == 0;
    case HID_REQ_CONTROL_GET_PROTOCOL:
      return boot_interface && in && request->wValue == 0 && request->wLength == 1;
    case HID_REQ_CONTROL_SET_PROTOCOL:
      return boot_interface && !in && request->wValue <= HID_PROTOCOL_REPORT && request->wLength == 0;
    default:
      return false;
  }
}

usbd_control_action_t usbd_control_request_cb(uint8_t rhport, uint8_t stage,
                                             const tusb_control_request_t *request)
{
  bool hid_class = request->bmRequestType == 0x21 || request->bmRequestType == 0xA1;
  bool configure = request->bmRequestType == 0 && request->bRequest == TUSB_REQ_SET_CONFIGURATION;
  bool get_interface = request->bmRequestType == 0x81 && request->bRequest == TUSB_REQ_GET_INTERFACE;
  bool set_interface = request->bmRequestType == 0x01 && request->bRequest == TUSB_REQ_SET_INTERFACE;
  if (!hid_class && !configure && !get_interface && !set_interface)
  {
    return USBD_CONTROL_DEFAULT;
  }

  if (stage == CONTROL_STAGE_SETUP)
  {
    uint8_t instance = route_by_interface((uint8_t)request->wIndex);
    control_kind_t kind = CONTROL_HID_CLASS;
    if (configure)
    {
      if (host_address == 0 || !usb_descriptor_cache_ready() || request->wIndex != 0 ||
          request->wLength != 0 || request->wValue > UINT8_MAX ||
          (request->wValue != 0 && usb_descriptor_cache_configuration((uint8_t)request->wValue) == NULL))
      {
        return USBD_CONTROL_REJECTED;
      }
      kind = CONTROL_CONFIGURATION;
    }
    else if (!routes_ready() || request->wIndex > UINT8_MAX || instance == UINT8_MAX)
    {
      return USBD_CONTROL_REJECTED;
    }
    else if (get_interface)
    {
      if (request->wValue != 0 || request->wLength != 1)
      {
        return USBD_CONTROL_REJECTED;
      }
      kind = CONTROL_GET_INTERFACE;
    }
    else if (set_interface)
    {
      if (request->wValue > UINT8_MAX || request->wLength != 0 ||
          usb_descriptor_cache_alternate((uint8_t)request->wIndex, (uint8_t)request->wValue) == NULL)
      {
        return USBD_CONTROL_REJECTED;
      }
      kind = CONTROL_SET_INTERFACE;
    }
    else if (!valid_hid_request(request, instance))
    {
      return USBD_CONTROL_REJECTED;
    }

    end_control();
    pc_control.request = *request;
    pc_control.kind = kind;
    pc_control.instance = instance;
    pc_control.paused_routes = 0;
    if (kind == CONTROL_CONFIGURATION)
    {
      pc_control.paused_routes = ALL_ROUTES;
    }
    else if (kind == CONTROL_SET_INTERFACE || (hid_class && request->bRequest == HID_REQ_CONTROL_SET_PROTOCOL))
    {
      pc_control.paused_routes = TU_BIT(instance);
    }
    pc_control.token = usbd_control_token();
    pc_control.started = tusb_time_millis_api();
    if (hid_class && request->bRequest == HID_REQ_CONTROL_SET_REPORT)
    {
      pc_control.state = CONTROL_RECEIVE;
      if (!tud_control_xfer(rhport, request, pc_control.payload, request->wLength))
      {
        end_control();
        return USBD_CONTROL_REJECTED;
      }
    }
    else
    {
      pc_control.state = CONTROL_SUBMIT;
    }
  }
  else if (stage == CONTROL_STAGE_DATA && pc_control.state == CONTROL_RECEIVE)
  {
    if (usbd_control_received() != request->wLength)
    {
      end_control();
      return USBD_CONTROL_REJECTED;
    }
    usbd_control_defer_status();
    pc_control.state = CONTROL_SUBMIT;
  }
  return USBD_CONTROL_HANDLED;
}

static void downstream_control_complete(tuh_xfer_t *xfer)
{
  host_control.pending = false;
  host_control.completed = true;
  host_control.result = host_control.cancel_requested ? XFER_RESULT_TIMEOUT : xfer->result;
  host_control.length = (uint16_t)xfer->actual_len;
  service_pending |= host_control.paused_routes;
}

static bool map_route(uint8_t instance)
{
  const usb_hid_interface_t *interface = usb_descriptor_cache_hid_interface(instance);
  if (interface == NULL)
  {
    return false;
  }
  uint8_t host_instance = tuh_hid_itf_get_index(host_address, interface->number);
  if (host_instance == UINT8_MAX)
  {
    usb_log("[HID] no downstream interface %u\r\n", (unsigned)interface->number);
    reconnect_requested = true;
    return false;
  }
  hid_route_t *route = &routes[instance];
  memset(route, 0, sizeof(*route));
  route->interface = *interface;
  route->host_instance = host_instance;
  route->enabled = true;
  service_pending |= TU_BIT(instance);
  usb_log("[HID] route if=%u host=%u device=%u in=%02X out=%02X\r\n",
          (unsigned)interface->number, (unsigned)host_instance, (unsigned)instance,
          (unsigned)interface->ep_in, (unsigned)interface->ep_out);
  return true;
}

static bool apply_layout(void)
{
  uint8_t value = (uint8_t)pc_control.request.wValue;
  if (pc_control.kind == CONTROL_CONFIGURATION)
  {
    const tusb_desc_configuration_t *configuration =
        (const tusb_desc_configuration_t *)usb_descriptor_cache_configuration(value);
    if (!usbh_reopen_configuration(host_address, configuration))
    {
      return false;
    }
    usb_descriptor_cache_activate_configuration(value);
    return usbd_control_apply_configuration(pc_control.token);
  }

  hid_route_t *route = &routes[pc_control.instance];
  uint8_t number = route->interface.number;
  const tusb_desc_interface_t *interface =
      (const tusb_desc_interface_t *)usb_descriptor_cache_alternate(number, value);
  if (!usbh_reopen_hid_interface(host_address, interface, route->interface.ep_in, route->interface.ep_out) ||
      !usbd_reopen_hid_interface(pc_control.token, interface, route->interface.ep_in, route->interface.ep_out))
  {
    return false;
  }
  usb_descriptor_cache_activate_alternate(number, value);
  bool mapped = map_route(pc_control.instance);
  select_latency_trace();
  return mapped;
}

static void finish_control(bool success, uint16_t length, unsigned result)
{
  bool replied;
  if (success && changes_layout())
  {
    success = apply_layout();
    if (!success)
    {
      reconnect_requested = true;
      result = XFER_RESULT_FAILED;
    }
    // Applying SET_CONFIGURATION already queues its status packet.
    replied = success && pc_control.kind == CONTROL_CONFIGURATION ? true :
              usbd_control_reply(pc_control.token, success, pc_control.payload, length);
  }
  else
  {
    replied = usbd_control_reply(pc_control.token, success, pc_control.payload, length);
  }
  usb_log("[CTRL] %02X %02X if=%u val=%04X req=%u actual=%u result=%u upstream=%s\r\n",
          (unsigned)pc_control.request.bmRequestType, (unsigned)pc_control.request.bRequest,
          (unsigned)pc_control.request.wIndex, (unsigned)pc_control.request.wValue,
          (unsigned)pc_control.request.wLength, (unsigned)length, result,
          replied ? (success ? "ok" : "stall") : "superseded");
  end_control();
}

static void control_task(uint32_t now)
{
  if (host_control.pending && host_address != 0 && !host_control.cancel_requested &&
      now - host_control.started >= CONTROL_TIMEOUT_MS)
  {
    host_control.cancel_requested = true;
    if (host_control.paused_routes)
    {
      reconnect_requested = true;
    }
    tuh_edpt_abort_xfer(host_address, 0);
  }
  if (host_control.completed && host_control.paused_routes &&
      (pc_control.state != CONTROL_WAIT || !usbd_control_is_current(host_control.token)))
  {
    if (host_control.result == XFER_RESULT_SUCCESS && host_address != 0)
    {
      reconnect_requested = true;
    }
    host_control.completed = false;
  }
  if (pc_control.state == CONTROL_IDLE)
  {
    return;
  }
  if (host_address == 0 || !usb_descriptor_cache_ready() ||
      !usbd_control_is_current(pc_control.token))
  {
    end_control();
    return;
  }

  const tusb_control_request_t *request = &pc_control.request;
  bool in = request->bmRequestType_bit.direction == TUSB_DIR_IN;
  if (pc_control.state == CONTROL_WAIT && host_control.completed && host_control.token == pc_control.token)
  {
    if (changes_layout() && (tud_task_event_ready() || tuh_task_event_ready()))
    {
      return;
    }
    uint16_t length = host_control.length;
    bool success = host_control.result == XFER_RESULT_SUCCESS && length <= request->wLength &&
                   (in || length == request->wLength);
    if (success && in)
    {
      memcpy(pc_control.payload, host_control.payload, length);
    }
    host_control.completed = false;
    finish_control(success, length, host_control.result);
    return;
  }
  if (now - pc_control.started >= CONTROL_TIMEOUT_MS)
  {
    finish_control(false, 0, XFER_RESULT_TIMEOUT);
    return;
  }
  if (pc_control.state != CONTROL_SUBMIT || host_control.pending || reconnect_requested)
  {
    return;
  }
  if (pc_control.kind == CONTROL_HID_CLASS && request->bRequest == HID_REQ_CONTROL_SET_PROTOCOL)
  {
    hid_route_t *route = &routes[pc_control.instance];
    // Let an already submitted upstream report finish before changing its format.
    if (route->input.sending || route->output.sending)
    {
      return;
    }
    route->input.count = 0;
    route->output.count = 0;
    route->discard_next_input = !tuh_hid_receive_ready(host_address, route->host_instance);
  }
  if (!in && request->wLength != 0)
  {
    memcpy(host_control.payload, pc_control.payload, request->wLength);
  }

  tuh_xfer_t transfer = {
    .daddr = host_address,
    .ep_addr = 0,
    .setup = request,
    .buffer = request->wLength != 0 ? host_control.payload : NULL,
    .complete_cb = downstream_control_complete,
  };
  host_control.token = pc_control.token;
  host_control.completed = false;
  host_control.cancel_requested = false;
  host_control.paused_routes = pc_control.paused_routes;
  if (tuh_control_xfer(&transfer))
  {
    host_control.started = now;
    host_control.pending = true;
    pc_control.state = CONTROL_WAIT;
  }
}

void usb_hid_bridge_host_mount(uint8_t address)
{
  host_address = address;
}

void usb_hid_bridge_host_unmount(uint8_t address)
{
  if (host_address == address)
  {
    host_address = 0;
    pc_control.state = CONTROL_IDLE;
    reconnect_requested = false;
    service_pending = retry_pending = 0;
    latency_trace.instance = UINT8_MAX;
    memset(routes, 0, sizeof(routes));
  }
}

void tud_mount_cb(void)
{
  memset(routes, 0, sizeof(routes));
  latency_trace.instance = UINT8_MAX;
  service_pending = retry_pending = 0;
  last_sample = tusb_time_millis_api();
  for (uint8_t instance = 0; instance < CFG_TUD_HID; instance++)
  {
    if (!map_route(instance))
    {
      break;
    }
  }
  select_latency_trace();
  usb_log("[DEVICE] mounted, speed=%s\r\n", tud_speed_get() == TUSB_SPEED_FULL ? "full" : "unexpected");
}

void tud_umount_cb(void)
{
  pc_control.state = CONTROL_IDLE;
  latency_trace.instance = UINT8_MAX;
  service_pending = retry_pending = 0;
  memset(routes, 0, sizeof(routes));
  usb_log("[DEVICE] unmounted\r\n");
}

void tuh_hid_report_received_cb(uint8_t address, uint8_t host_instance, const uint8_t *report, uint16_t length)
{
  uint8_t instance = route_by_host(address, host_instance);
  if (instance == UINT8_MAX || !routes_ready())
  {
    return;
  }
  hid_route_t *route = &routes[instance];
  if (!route->discard_next_input && !route_paused(instance))
  {
    report_t *queued = enqueue(&route->input, report, length);
    const volatile irq_stamp_t *stamp = &rx_stamp[tu_edpt_number(route->interface.ep_in)];
    if (queued != NULL && stamp->present)
    {
      queued->rx_cycles = stamp->cycles;
      queued->rx_ms = tusb_time_millis_api();
      queued->timed = true;
    }
  }
  route->discard_next_input = false;
  service_route(instance);
}

void tuh_hid_report_sent_cb(uint8_t address, uint8_t host_instance, const uint8_t *report, uint16_t length)
{
  (void)report;
  uint8_t instance = route_by_host(address, host_instance);
  if (instance != UINT8_MAX && routes_ready())
  {
    complete_report(&routes[instance].output, true, length);
    service_route(instance);
  }
}

void tuh_hid_report_failed_cb(uint8_t address, uint8_t host_instance, uint8_t endpoint, xfer_result_t result)
{
  (void)result;
  uint8_t instance = route_by_host(address, host_instance);
  if (instance != UINT8_MAX && routes_ready())
  {
    if (endpoint & TUSB_DIR_IN_MASK)
    {
      routes[instance].input.errors++;
    }
    else
    {
      complete_report(&routes[instance].output, false, 0);
    }
    retry_pending |= TU_BIT(instance);
  }
}

void tud_hid_report_complete_cb(uint8_t instance, const uint8_t *report, uint16_t length)
{
  (void)report;
  measure_latency(instance, length);
  complete_report(&routes[instance].input, true, length);
  if (routes_ready())
  {
    service_route(instance);
  }
}

void tud_hid_report_failed_cb(uint8_t instance, hid_report_type_t type, const uint8_t *report, uint16_t length)
{
  (void)report;
  if (type == HID_REPORT_TYPE_INPUT)
  {
    complete_report(&routes[instance].input, false, length);
    retry_pending |= TU_BIT(instance);
  }
  else
  {
    routes[instance].output.errors++;
  }
}

bool tud_hid_out_ready_cb(uint8_t instance)
{
  return !route_paused(instance) && routes[instance].output.count < REPORT_QUEUE_DEPTH;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, uint8_t *buffer, uint16_t length)
{
  (void)instance;
  (void)id;
  (void)type;
  (void)buffer;
  (void)length;
  return 0; // HID EP0 requests are handled by usbd_control_request_cb.
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, const uint8_t *report, uint16_t length)
{
  (void)id;
  (void)type;
  if (routes[instance].enabled && routes_ready())
  {
    enqueue(&routes[instance].output, report, length);
    service_pending |= TU_BIT(instance);
  }
}

void usb_hid_bridge_task(void)
{
  uint32_t now = tusb_time_millis_api();
  control_task(now);
  if (!routes_ready())
  {
    return;
  }

  if (now != last_retry)
  {
    service_pending |= retry_pending;
    retry_pending = 0;
    last_retry = now;
  }

  uint32_t pending = service_pending;
  service_pending = 0;
  for (uint8_t instance = 0; pending != 0; instance++, pending >>= 1)
  {
    if (pending & 1u)
    {
      service_route(instance);
    }
  }

  // Process a pending USB completion before closing the window that can contain its timestamp.
  if (latency_trace.instance != UINT8_MAX &&
      (int32_t)(now - latency_trace.end_ms) >= 0 && !tud_task_event_ready())
  {
    advance_latency_trace(now);
  }

  bool log_sample = now - last_sample >= RATE_SAMPLE_MS;
  if (!log_sample)
  {
    return;
  }

  for (uint8_t instance = 0; instance < CFG_TUD_HID; instance++)
  {
    hid_route_t *route = &routes[instance];
    if (!route->enabled)
    {
      continue;
    }
    report_queue_t *in = &route->input;
    report_queue_t *out = &route->output;
    if (in->received || in->sent || in->errors || out->received || out->sent || out->errors)
    {
      usb_log("[RATE] if=%u ms=%lu in=%lu/%lu err=%lu peak=%u out=%lu/%lu err=%lu peak=%u\r\n",
              (unsigned)route->interface.number, (unsigned long)(now - last_sample),
              (unsigned long)in->received, (unsigned long)in->sent, (unsigned long)in->errors,
              (unsigned)in->peak, (unsigned long)out->received, (unsigned long)out->sent,
              (unsigned long)out->errors, (unsigned)out->peak);
    }
    in->received = in->sent = in->errors = in->peak = 0;
    out->received = out->sent = out->errors = out->peak = 0;
    log_latency(route);
  }
  last_sample = now;
}

bool usb_hid_bridge_take_reconnect(void)
{
  bool requested = reconnect_requested;
  reconnect_requested = false;
  return requested;
}
