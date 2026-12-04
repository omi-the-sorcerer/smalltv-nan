# smalltv-fw · Panel de consumos de NaN para la GeekMagic SmallTV-PRO

Firmware propio para la **GeekMagic SmallTV-PRO** (ESP32-WROOM-32, pantalla 240×240) que convierte la pantallita
en un **panel de consumos de [nan.builders](https://nan.builders)**: créditos y tokens de los últimos días,
aprovechamiento de la caché y estado del sistema, consultando la API de NaN por HTTPS.

Sustituye al firmware de GeekMagic **sin perder la posibilidad de volver a él**: usa las dos ranuras OTA
(A/B) y tiene vuelta atrás automática.

## Qué hace

- **Panel NaN** dibujado por el propio ESP32 (LovyanGFX, por franjas de 240×80 porque no hay RAM contigua para
  la pantalla entera). Consulta la API cada 5 minutos.
  - Toque en la pantalla: cambia de página (uso / sistema). Pulsación larga: refresca.
- **Web de ajustes** en `http://<ip-de-la-smalltv>/`: brillo, modo noche, rotación, umbrales, intervalo y clave
  de API (la de la web tiene prioridad sobre la compilada).
- **API local**: `/api/status`, `/api/settings` (POST), `/api/action?do=refresh|page|restart|revert`,
  `/cfg?invert=&rot=&bl=` para ajustar la pantalla sin reflashear.
- **OTA A/B segura**: `/update` escribe en la otra ranura; la actual queda de respaldo. Se niega a pisar el
  firmware original de GeekMagic salvo con `?force=1`.
- **Vuelta atrás automática**: 3 arranques sin llegar a estable (WiFi + 60 s), o sin WiFi a los 90 s, vuelve a la
  versión anterior. Desenchufar 3 veces seguidas rápido hace lo mismo (botón del pánico). `/revert` lo fuerza.

## Compilar

Se compila con PlatformIO dentro de Docker (espressif32@6.9.0, IDF 4.4.7, la misma base que el original):

```sh
cp src/secrets.h.example src/secrets.h      # y rellena WIFI_SSID, WIFI_PASS y NAN_API_KEY
docker build -t smalltv-pio docker/
docker run --rm -v "$PWD":/proj smalltv-pio pio run
```

`src/secrets.h` no se sube a git (está en `.gitignore`), ni tampoco los `.bin`.

Las fuentes VLW, el logotipo y la web embebida (gzip) se generan con `tools/gen_assets.py`.

## Instalar

La primera vez, desde el firmware original de GeekMagic, por su propia página de actualización OTA.
Después, con el script de despliegue:

```sh
SMALLTV_HOST=192.168.x.y tools/smalltv-deploy            # sube el último build a la otra ranura
SMALLTV_HOST=192.168.x.y tools/smalltv-deploy --stock    # reinstala el original (si tienes su .bin)
```

## Hardware (SmallTV-PRO)

- ESP32-WROOM-32, flash de 8 MB. Particiones en `partitions.csv` (app0/app1 de 2176 KB y SPIFFS).
- Pantalla SPI: CLK 18, MOSI 23, sin CS (SPI modo 3), DC 2, RST 4, retroiluminación en 25 (invertida).
  Táctil en GPIO32.
- Rescate por serie: pads bajo la pantalla (1 GND, 2 TX, 3 RX, 5 GPIO0) con un USB-TTL de 3,3 V. El USB-C solo
  alimenta.

> Úsalo bajo tu responsabilidad: cambiar el firmware de un dispositivo siempre tiene algún riesgo.
> Antes de nada, guarda una copia del firmware original.
