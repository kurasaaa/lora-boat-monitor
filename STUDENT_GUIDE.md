# Student guide: running the boat monitor (no coding needed)

You never need to edit code to run a demo. The boards come already programmed.
If something here does not work, use the **Problems** table at the end.

## What the three parts are

| Part | What it does | Power |
|---|---|---|
| **Boat box** (ESP32 + GPS + LoRa radio) | Sends the boat's position, tilt and SOS by radio every 2 s | Its battery, or USB |
| **Gateway box** (ESP32 + LoRa radio) | Hears the boat by radio and passes it to the laptop over Wi-Fi | USB (laptop, phone charger or power bank) |
| **Laptop** | Shows the dashboard (map, status, SOS alarm) | Normal |

The gateway and the laptop must be on **the same Wi-Fi**. A phone hotspot works.
The gateway only works on **2.4 GHz** Wi-Fi (not 5 GHz-only networks).

## On the day, in this order

1. **Laptop:** connect it to the Wi-Fi you will use.
2. **Laptop:** in the project folder, double-click **`START_DASHBOARD.bat`**.
   - A black window opens. **Keep it open** the whole time (closing it stops the dashboard).
   - The first time it may take a minute. If Windows asks about the firewall, click **Allow**.
   - The browser opens the dashboard at `http://localhost:5000`.
3. **Gateway:** plug it into power.
   - If it already knows this Wi-Fi, nothing else is needed.
   - If this is a new place or a new Wi-Fi, do **Connecting the gateway to Wi-Fi** below.
4. **Boat box:** switch it on. Take it **outside or near a window** so the GPS can find satellites (can take 1-5 minutes the first time).
5. Within a few seconds the dashboard shows data. The boat appears on the map once GPS has a fix.

## Connecting the gateway to Wi-Fi (new place or new network)

The gateway does this by itself. Whenever it cannot reach its Wi-Fi it opens its own
hotspot, about 1 minute after losing Wi-Fi (or right after switching on).

1. On your phone, open the Wi-Fi list and join **`Gateway-Setup`**.
   - Password: the one written on the gateway box. (Whoever programmed it set it as
     `GATEWAY_AP_PASSWORD` in `gatewayesp32/secrets.h`. Ask them to write it on a sticker.)
2. A setup page should open by itself. If it does not, open the browser and go to **`192.168.4.1`**.
3. Tap **Configure WiFi**, pick your network, type its password, and tap **Save**.
4. The `Gateway-Setup` hotspot disappears. That means it worked.
   If it comes back after about a minute, the password was wrong. Repeat from step 1.

The gateway remembers the network. If the Wi-Fi drops it keeps listening to the boat
and saves the last 32 messages. It sends them once Wi-Fi is back. If Wi-Fi stays down,
the hotspot opens again so you can choose another network.

## Showing the SOS

1. Press the **SOS button** on the boat box once.
2. Within a few seconds the dashboard shows a full-screen red **SOS** alarm.
3. Click **Acknowledge** to clear it. Only the dashboard can clear an SOS, not the boat.

Tilting the boat box past about 45° for 10 s, or water reaching the water sensor,
also raises an SOS.

## What the dashboard words mean

| Word | Meaning |
|---|---|
| On time | The boat is being heard |
| No data yet | Nothing heard since the dashboard started |
| Lost contact | No message from the boat for more than 60 s |
| Overdue | The trip is taking longer than expected |
| Relayed via R1 | The message came through a relay box, not straight from the boat |
| View boat | If there are several boats, pick which one the cards and map show |

## Problems

| What you see | What to do |
|---|---|
| Double-clicking `START_DASHBOARD.bat` says Python is not installed | Install Python from python.org and tick **"Add python.exe to PATH"** during install. Then double-click again. |
| Dashboard stays on "No data yet" | Check the gateway is powered. Check the laptop and gateway are on the same Wi-Fi. If `Gateway-Setup` shows in the phone's Wi-Fi list, connect the gateway (see above). |
| `Gateway-Setup` keeps coming back | The Wi-Fi password was wrong, or the network is 5 GHz-only. Pick a 2.4 GHz network or a phone hotspot. |
| Data shows but there is no boat on the map | GPS has no fix yet. Move the boat box outside and wait a few minutes. |
| Dashboard worked, then stopped | Check the black window is still open. If it closed, double-click `START_DASHBOARD.bat` again. Past data is kept. |
| Boat far away and the signal drops | Bring it closer, or place a relay box halfway. |

## What you must NOT claim in the presentation

This is a student prototype. It does **not**:
- guarantee every message arrives (radio messages can be lost),
- alert a rescue service (the SOS only shows on this dashboard),
- measure sea state ("calm/rough" is only the box's tilt),
- have tested waterproofing, or certified legal radio settings (power and duty cycle must be checked against NTC rules),
- support a real fleet (several boats work on the dashboard, but this was not field-tested).

Test status of every feature is in `TEST_PLAN.md`.
