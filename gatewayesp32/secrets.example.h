// Copy this file to secrets.h (same folder; gitignored) and set your own values.
// Never commit secrets.h.

// Password for the "Gateway-Setup" Wi-Fi hotspot the gateway opens whenever it
// has no Wi-Fi. WPA2: at least 8 characters. Change it; anyone who knows it
// can change the gateway's Wi-Fi.
#define GATEWAY_AP_PASSWORD "change-me-please"

// Optional: Wi-Fi used on the very first boot, before any network has been
// chosen in the hotspot. Remove the // from both lines to use it.
// Normally leave these commented out and pick the Wi-Fi from a phone instead.
// #define WIFI_SSID "your-wifi-name"
// #define WIFI_PASS "your-wifi-password"
