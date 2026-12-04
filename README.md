# smalltv-nan · Panel de consumos de NaN para las pantallitas GeekMagic SmallTV

Firmwares propios que convierten las pantallitas **GeekMagic SmallTV** en un **panel de consumos de
[nan.builders](https://nan.builders)**: créditos que quedan, aprovechamiento de la caché, gasto de hoy y de ayer
y las barras de los últimos 14 días, consultando la API de NaN por HTTPS cada pocos minutos.

Hay dos versiones, una por modelo, que comparten diseño, web de ajustes y API local:

| Carpeta | Modelo | Chip | Particularidades |
|---|---|---|---|
| [`smalltv-pro/`](smalltv-pro) | SmallTV-**PRO** | ESP32-WROOM-32, 8 MB | táctil (toque = página, largo = refrescar), **OTA A/B con vuelta atrás automática** |
| [`smalltv/`](smalltv) | SmallTV (normal) y clones «Smart Weather Clock» | ESP8266EX, 4 MB | sin táctil (las páginas pasan solas), se recupera siempre por el **cable USB-C** (CH340) |

```
smalltv-nan/
├── common/        compartido: assets.h (fuentes, logo, web), root_ca.h, secrets.h.example
├── web/           web de ajustes (la misma para los dos; se adapta al modelo)
├── tools/         gen_assets.py (genera common/assets.h) y smalltv-deploy (PRO)
├── docker/        entorno de compilación (PlatformIO)
├── smalltv-pro/   firmware ESP32
└── smalltv/       firmware ESP8266
```

## Qué hacen los dos

- **Panel NaN** con dos páginas: *usage* (créditos, caché de 15 días, hoy/ayer, 14 días) y *system* (versión, IP,
  WiFi, memoria, estado de la API).
- **Web de ajustes** en `http://<ip>/`: brillo, modo noche, rotación, umbrales de aviso, cada cuánto se refresca,
  paso automático de página y la clave de API (la de la web tiene prioridad sobre la compilada).
- **API local**: `GET /api/status`, `POST /api/settings`, `POST /api/action?do=refresh|page|restart`.
- TLS validando el certificado raíz real (`common/root_ca.h`), con la hora por NTP.

Solo la PRO: táctil, `/revert`, OTA A/B que se niega a pisar el firmware original de GeekMagic salvo con
`?force=1`, y vuelta atrás automática (3 arranques fallidos, o sin WiFi a los 90 s, o desenchufar 3 veces rápido).

## Compilar

```sh
cp common/secrets.h.example common/secrets.h     # rellena WIFI_SSID, WIFI_PASS y NAN_API_KEY (no va a git)
docker build -t smalltv-pio docker/
docker run --rm -v "$PWD":/proj -w /proj/smalltv-pro smalltv-pio pio run   # PRO   → smalltv-pro/.pio/build/smalltv/firmware.bin
docker run --rm -v "$PWD":/proj -w /proj/smalltv     smalltv-pio pio run   # normal → smalltv/.pio/build/smalltv/firmware.bin
```

Si cambias `web/index.html` o las fuentes, regenera `common/assets.h` con `python3 tools/gen_assets.py`
(necesita Pillow, `rsvg-convert` y las fuentes indicadas al principio del script).

## Instalar

**SmallTV-PRO**: la primera vez, desde la página de actualización del firmware original. Después:

```sh
SMALLTV_HOST=192.168.x.y tools/smalltv-deploy            # sube el último build a la otra ranura
SMALLTV_HOST=192.168.x.y tools/smalltv-deploy --stock    # reinstala el original (si tienes su .bin)
```

**SmallTV normal**: la primera vez por el cable USB-C (el original no trae OTA). **Haz antes una copia completa**:

```sh
esptool --port /dev/ttyUSB0 --baud 230400 read-flash 0 0x400000 smalltv-original.bin   # copia
esptool --port /dev/ttyUSB0 --baud 230400 write-flash 0 smalltv/.pio/build/smalltv/firmware.bin
```

A 460800 baudios el CH340 pierde datos: usa 230400. Después, por WiFi:

```sh
curl -F firmware=@smalltv/.pio/build/smalltv/firmware.bin http://192.168.x.y/update
```

Para volver al original: `esptool … write-flash 0 smalltv-original.bin`.

## Hardware

**PRO** (ESP32): pantalla SPI CLK 18, MOSI 23, sin CS (modo 3), DC 2, RST 4; retroiluminación en 25 (invertida);
táctil en GPIO32. Rescate por serie: pads bajo la pantalla (1 GND, 2 TX, 3 RX, 5 GPIO0) con USB-TTL de 3,3 V.

**Normal** (ESP8266): pantalla ST7789 240×240, MOSI 13, SCLK 14, sin CS, DC 0, RST 2; retroiluminación en 5
(invertida). Con LovyanGFX la pantalla se queda negra en el ESP8266: se usa TFT_eSPI.

Los ajustes de la versión ESP8266 se guardan a partir del byte 512 de la EEPROM, así que si vuelves al firmware
que tenías (por OTA o por cable), su configuración sigue intacta.

> Úsalo bajo tu responsabilidad: cambiar el firmware de un dispositivo siempre tiene algún riesgo.
> Las dos versiones están probadas en hardware real (SmallTV-PRO y un clon «Smart Weather Clock» ESP8266).
