# External OTA Bridge

Receive a firmware image from a client connected to the bridge's own Wi-Fi access point, stage it in LittleFS, and offer it to other mesh nodes through the existing painlessMesh OTA protocol.

The example does **not** update the bridge itself. It adds no OTA wire types: announcements, data requests, and data remain types 10, 11, and 12.

## Build

Enable the opt-in controller for every translation unit:

```ini
build_flags = -DPAINLESSMESH_ENABLE_EXTERNAL_OTA_UPLOAD
```

The supplied `platformio.ini` builds for ESP32 and ESP8266:

```sh
pio run -e esp32
pio run -e esp8266
```

The mesh name and password in the sketch are examples; replace them for your network.

## Upload

The HTTP server listens only on the bridge AP address. Connect the client to that AP, then send a multipart POST to `/upload` with the image in the `firmware` field and these headers:

- `Authorization: Bearer <provisioned-token>`
- `X-OTA-Role: sensor` or `actuator`
- `X-OTA-Hardware: ESP32` or `ESP8266`
- `X-OTA-Size`: exact image size in bytes
- `X-OTA-Part-Size`: optional, 1–1024; defaults to 1024
- `X-OTA-Forced`: optional, `1` to force an offer
- `X-OTA-MD5`: optional expected image MD5

`GET /status` reports the upload state, error, byte counters, and computed MD5. `POST /upload` returns the ready state after all bytes have arrived, storage has committed, and validation has passed. The loop then starts the existing OTA offer. An active offer window does not mean every receiver has finished.

The placeholder token is deliberately rejected. Provision a real secret in the application before use; do not deploy the example unchanged.

## Security and storage

- Authorization is required. Adapt `authorizeUpload()` to your credential and target policy.
- HTTP provides no transport encryption. Do not expose this listener to the Internet.
- MD5 detects transfer corruption; it is not a firmware signature or proof of publisher identity. Add image signing and partition/header validation in `validate` when required.
- Firmware stays in application-owned LittleFS storage, not a firmware-sized RAM buffer. Ensure the partition has enough free space.
- Use one `ExternalUpload` controller per mesh sender. The controller, storage callbacks, and read buffer must outlive the offer task.
- A failed, cancelled, or timed-out upload discards staging. Reset only after the offer task has stopped.

See `USER_GUIDE.md` for the transport-independent `ExternalUpload` API.
