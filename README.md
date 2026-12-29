# Pocket AI Assistant

A voice assistant on a tiny e paper board. Hold a button, ask a question out loud, and read ChatGPT's answer on the screen. Long answers are split into pages you swipe through, like the previous e-reader I built. Available in 30+ languages, including latin, cyrillic, CJK,...

![image alt]{https://github.com/hien-cmd/esp32s3-pocket-ai/blob/f631b80cf9cefa643e4688bbc90c003ea2392e27/pocket-ai-image.jpeg}

## How it works

1. Hold BOOT and ask your question, for up to 8 seconds.
2. The board sends the recording over wifi to OpenAI Whisper, which turns it into text.
3. ChatGPT (`gpt-4o-mini`) answers in the language you asked in.
4. The answer appears on the screen, ready to swipe through.

## What you need

* [Waveshare ESP32 S3 Touch ePaper 1.54](https://docs.waveshare.com/ESP32-S3-ePaper-1.54), the black and white version with touch
* A 2.4 GHz wifi network
* An [OpenAI API key](https://platform.openai.com/api-keys) with credit on the account
* The Arduino IDE

## Setup

1. In the Boards Manager, install **esp32 by Espressif Systems**, version **3.1.3**. Pick that number rather than the latest: 3.3.13 crashes this sketch at startup, and 4.0.0 can't build it.
2. In the Library Manager, install **GxEPD2**, **U8g2_for_Adafruit_GFX**, **Adafruit GFX Library** and **ArduinoJson** (version 7).
3. Open `chatgpt_voice_assistant.ino` and fill in `WIFI_SSID`, `WIFI_PASSWORD` and `OPENAI_API_KEY` near the top.
4. In the Tools menu, set:
   * Board: **ESP32S3 Dev Module**
   * USB CDC On Boot: **Enabled**
   * Partition Scheme: **Huge APP (3MB No OTA/1MB SPIFFS)**
   * PSRAM: **OPI PSRAM** for V2 boards (marked V2 on the back), or **QSPI PSRAM** for V1
5. Connect the board by USB and click Upload.


## Using it

* **Ask:** hold BOOT while you talk, then let go.
* **Scroll:** swipe up for the next page and down for the one before. The top right corner shows where you are, like 2/5.
* **Turn on (battery):** hold PWR for about 2 seconds, then let go.
* **Turn off (battery):** hold PWR for about a second.

## Good to know

* Each question stands alone. The assistant doesn't remember earlier ones.
* Your recordings are sent to OpenAI, which charges for each question.
* The screen can show Latin (including Vietnamese), Greek, Cyrillic, Hebrew and Arabic letters. Arabic letters aren't joined up, and other scripts such as Chinese show as question marks.
* The sketch doesn't check OpenAI's security certificate, so use it on wifi networks you trust.

## Settings

These are near the top of the sketch:

* `MAX_RECORD_SECONDS`: the longest question you can ask, in seconds (8)
* `FAST_PAGE_TURNS`: how many quick page turns happen before a full screen flash clears any ghosting (5). Set it to 0 for a full flash every time.
* `SWIPE_DISTANCE`: how far a finger must move to turn the page (40)

To change the AI model or its instructions, edit `ask_chatgpt()`.

## If something goes wrong

* **The board keeps restarting, or the screen never changes:** check that the esp32 board package is version 3.1.3 and that the PSRAM setting matches your board. With 3.3.13, the ES8311 driver's old I2C code clashes with the package's new one. Version 4.0.0 also removed the audio driver this sketch uses.
* **"No Wi-Fi":** check the network name and password, then restart the board.
* **"Could not understand audio":** speak a little longer and closer to the board. If it happens every time, your API key may be wrong or out of credit.
* **"Clip too short or missing Wi-Fi":** keep holding BOOT the whole time you talk.
* **Something else:** open the Serial Monitor at 115200 baud to see what the board is doing.

## Built with

* [GxEPD2](https://github.com/ZinggJM/GxEPD2) by Jean Marc Zingg
* [U8g2_for_Adafruit_GFX](https://github.com/olikraus/U8g2_for_Adafruit_GFX) by Oliver Kraus
* [Adafruit GFX Library](https://github.com/adafruit/Adafruit-GFX-Library)
* [ArduinoJson](https://github.com/bblanchon/ArduinoJson) by Benoit Blanchon
* [ES8311 driver](https://github.com/espressif/esp-bsp/tree/master/components/es8311) by Espressif
* OpenAI Whisper and ChatGPT
