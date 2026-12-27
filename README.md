# Automated Parking System (ESP32)

An ESP32-based automated parking system built with PlatformIO. It tracks parking slots, controls the gate with RFID and a servo motor, shows live status on an I2C LCD, calculates parking fees, and sends email receipts via Gmail.

## Features
- 4 parking slots (`TOTAL_SLOTS = 4`)
- RFID card access (MFRC522) and servo gate control
- I2C LCD display with scrolling text
- Billing calculation (Rs. 10/min, minimum Rs. 20)
- Email receipts via Gmail SMTP
- Serial commands: `STATUS`, `MEMBERS`, `IN`, `OUT`, `RESET`, `RESETCARDS`

## Setup
1. Open the project folder in VS Code with **PlatformIO**.
2. Open `src/main.cpp` and replace the placeholders with your own details:
   - `WIFI_SSID` & `WIFI_PASSWORD` (2.4 GHz Wi-Fi)
   - `SENDER_EMAIL` & `SENDER_APP_PASSWORD` (Gmail + 16-char App Password)
   *(A template is also included in `include/secrets.example.h`.)*
3. Connect your ESP32 and click **Upload (`→`)** in PlatformIO.

## Security Note
Do not upload your real Wi-Fi password, Gmail address, or App Password to a public repository.
