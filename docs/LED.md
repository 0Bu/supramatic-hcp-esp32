# Status LED

The first matching row takes priority. See [status LED logic](../main/logic/status_led.hpp).

| Pattern | State |
| --- | --- |
| White solid | Factory reset running after a five-second hold. |
| Red strobe | Reset warning at three seconds. Release before five seconds to cancel. |
| Three red flashes | Setup owner has stopped publishing for two seconds. |
| White blinking for three seconds | HomeKit Identify. |
| Three red flashes | Fault. |
| Dark | Starting. |
| Slow blue blink | Matter/BLE commissioning open. |
| Fast yellow blink | Wi-Fi connecting or disconnected. |
| Violet flash | Wi-Fi up, ready for HomeKit pairing. |
| Two red flashes | Paired, HCP feedback unavailable. |
| Green solid | Wi-Fi up, HomeKit paired and fresh HCP traffic. |
