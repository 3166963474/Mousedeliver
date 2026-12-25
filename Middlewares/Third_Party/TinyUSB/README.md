# TinyUSB for Mousedeliver

The Keil project builds the STM32F4 DWC2, USB Host and Device, HID, and bare-metal OSAL sources from TinyUSB [0.21.0](https://github.com/hathach/tinyusb/tree/dae3f9a366bfcddbf9dcf1b48d7500286a849539). The pinned commit is `dae3f9a366bfcddbf9dcf1b48d7500286a849539`.

The local change in `dcd_dwc2.c` lets the application opt out of the driver's automatic Device connection at startup. `tusb_config.h` opts out so the upstream port can stay detached until the bridge explicitly calls `tud_connect()` with PC VBUS present and upstream descriptors ready.

The Device core and DWC2 driver also use the application-selected EP0 packet size for the active connection. Mousedeliver supplies the downstream full-speed Device descriptor's `bMaxPacketSize0` before attaching upstream. The control buffer remains sized for the largest supported packet.

The Device core validates descriptor selectors before answering and resolves SET_CONFIGURATION by `bConfigurationValue`. Reconfiguration preserves the current SETUP packet and bus state while resetting the class drivers and endpoints. Failed EP0 transactions stop advancing the control transfer. The HID driver validates the interface request and descriptor index before returning HID or Report bytes.

The bridge uses TinyUSB HID endpoint APIs and asynchronous Host EP0 transfers. The Device EP0 hook can defer a response or the status stage of an OUT request until the downstream result arrives. A SETUP token prevents an old completion from replying to a new request. The DWC2 Device reserves 64-byte interrupt IN FIFOs per endpoint so an alternate setting can reopen one interface's endpoints. The Host supports reopening the corresponding class bindings and suppresses completions from aborted control channels.

The DWC2 slave-mode Host completes a successful direct full-speed, single-packet 1 ms interrupt IN transfer as soon as XFRC is reported with CHENA clear. Issuing CHDIS in that state deferred the completion by a frame on the STM32F407 and caused every other mouse poll to be missed.

The optional DWC2 IN completion hooks capture the STM32 cycle counter in the Host and Device interrupt handlers. The application pairs the stamps using its report queue and emits per-interface summaries from the main task.

The original ESP32 bridge (`esp32_kbme`, baseline `c4a2f79`) informed the interface routing and report handling. Mousedeliver uses memory queues on one STM32 and preserves the downstream response length and status on HID control requests.

The CubeMX file records the pin and clock settings. If CubeMX regenerates the Keil files, preserve the TinyUSB source group and include path, the TinyUSB init and task calls, and the exclusion of the generated HAL USB init calls and sources from the Keil target.
