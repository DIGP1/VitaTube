# VitaTube

Un cliente homebrew de YouTube para PlayStation Vita escrito en C (`v2.20`). Permite conectarse **directamente a YouTube sin servidores privados ni VPS**, iniciar sesión con tu cuenta de Google, sincronizar tu historial y tiempo de visualización real, explorar Inicio con scroll infinito, Tendencias, Suscripciones y Shorts (en vista estándar y pantalla completa vertical), leer comentarios y reproducir videos hasta **720p 60fps** y transmisiones en directo mediante decodificación por hardware (`SceVideodec` + `libmpv` GXM) sobre `vita2d`.

> Proyecto homebrew no oficial, sin fines de lucro y sin afiliación con YouTube ni Google, desarrollado para la comunidad de PlayStation Vita.

---

## Capturas

| Inicio |
|---|
| ![Inicio](docs/screenshots/home.png) |

| Búsqueda | Reproductor |
|---|---|
| ![Búsqueda](docs/screenshots/search.png) | ![Reproductor](docs/screenshots/player.png) |

| Directos (En vivo) | Configuración / Biblioteca |
|---|---|
| ![Directos](docs/screenshots/live.png) | ![Configuración](docs/screenshots/settings.png) |

| Shorts (Vista normal) | Shorts (Pantalla completa / Modo vertical) |
|---|---|
| ![Shorts normal](docs/screenshots/shorts_normal.png) | ![Shorts pantalla completa](docs/screenshots/shorts_fullscreen.png) |

| Inicio de sesión (Google OAuth 2.0) | Suscripciones |
|---|---|
| ![Inicio de sesión](docs/screenshots/login.png) | ![Suscripciones](docs/screenshots/subscriptions.png) |

| Comentarios |
|---|
| ![Comentarios](docs/screenshots/comments.png) |

---

## Características

- **Conexión 100% directa a YouTube (sin VPS ni Piped):** consulta el catálogo, búsquedas, Shorts, comentarios y extrae los flujos HLS/MP4 directamente desde la API de YouTube InnerTube y los servidores de YouTube, con un muxer MPEG-TS (`ISO/IEC 13818-1`) integrado en C que intercala video H.264 y audio AAC por marca de tiempo PTS en tiempo real.
- **Reproducción acelerada por hardware (`SceVideodec` + `libmpv` GXM):**
  - Renderizado zero-copy en pantalla completa (`960×544`) con `hwdec=vita` y soporte hasta **720p 60fps** (`1280×720`) en videos horizontales.
  - **Descarga HLS paralela aislada al Núcleo 2** (2 hilos de video + 1 hilo de audio con keep-alive TLS, control de ritmo adaptativo y escrituras suaves a `ux0:`) para arranques rápidos y reproducción fluida sin tirones.
  - **Animación circular de carga/buffer:** indicador giratorio estilo YouTube en el centro de la pantalla tanto durante la carga inicial como cuando la reproducción espera más buffer.
  - **Lista dinámica de calidades:** muestra las calidades reales disponibles para el video actual (`144p`, `240p`, `360p`, `480p`, `720p`, `720p 60fps`) desde el menú de Configuración del reproductor.
- **Transmisiones en directo (`EN VIVO`):**
  - Insignia roja `EN VIVO` en tarjetas de Inicio, Búsqueda y videos relacionados.
  - Arranque directo en el **borde en vivo actual** (sin empezar desde el inicio del DVR) y ajuste automático a `480p 30fps` para máxima estabilidad.
- **YouTube Shorts completos (dos modos de visualización):**
  - **Vista estándar:** marco vertical `9:16` con barra lateral, avatar del canal, botón de suscripción, like/dislike, comentarios, barra de progreso roja continua y avance rápido.
  - **Pantalla completa (Modo teléfono vertical):** rota la interfaz y el video 90° para aprovechar toda la pantalla (`544×960`), con opción para invertir el giro (`Select`).
  - Feed personalizado con **scroll infinito** (`reel_watch_sequence`), reproducción en bucle, precarga silenciosa, filtrado de Shorts ya vistos y selección automática de resolución compatible con aceleración por hardware (`480×854` `hwdec=vita`).
- **Inicio de sesión con Google (OAuth 2.0 Device Flow) e historial sincronizado:**
  - Vincula tu cuenta desde tu teléfono o PC usando el código en pantalla, con guardado de sesión y renovación automática de tokens.
  - Reporta en tiempo real a YouTube el **tiempo exacto reproducido** (`playback` / `watchtime`) para videos, directos y Shorts, apareciendo en el historial de tu cuenta en otros dispositivos (sin volver a reportar Shorts que ya se vieron completos al repetirse en bucle).
- **Secciones integradas:**
  - **Inicio** personalizado con **scroll infinito**, estantería de Shorts y detección automática de región por IP.
  - **Shorts** con reproducción continua en vista normal o pantalla completa.
  - **Tendencias** regionales con carga de miniaturas en segundo plano.
  - **Suscripciones** con tu feed real de canales suscritos.
  - **Biblioteca** con historial local persistente (y opción para vaciarlo).
  - **Configuración** para calidad preferida, autoplay y gestión de cuenta de Google.
- **Búsqueda estilo TV con sugerencias en tiempo real:** teclado en pantalla (`ABC` y `&123`), autocompletado en vivo mientras escribes e historial de búsquedas recientes.
- **Interfaz híbrida (botones + táctil) con íconos de PS Vita:** íconos reales de botones integrados en la UI, soporte táctil frontal (navegación, barra de progreso, pausa, comentarios y carrusel de relacionados), panel táctil trasero y efectos de sonido sintetizados por `sceAudioOut`.

---

## Cómo funciona

```text
Interfaz vita2d (C, src/ui/)
   ├── Autenticación (src/auth/)               ──▶  Google OAuth 2.0 (Device Flow)
   ├── Catálogo / Shorts / Subs / Comentarios  ──▶  YouTube InnerTube API (directo)
   ├── Historial y Watchtime                   ──▶  youtube.com/api/stats/{playback,watchtime}
   ├── Descarga HLS paralela + Muxer MPEG-TS   ──▶  libcurl + OpenSSL (Núcleo 2 -> ux0:stream.mp4)
   └── Reproducción (src/player/)              ──▶  libmpv (GXM zero-copy) + FFmpeg + SceVideodec
```

- **Autenticación y cuenta:** utiliza **OAuth 2.0 Device Flow** (`src/auth/`) para vincular cuentas de Google sin introducir contraseñas en la consola, renovando automáticamente el `access_token`.
- **Metadatos, feed e historial:** consulta directamente **YouTube InnerTube** (`src/innertube/`) para Inicio con paginación, Tendencias, Suscripciones, feed infinito de Shorts, búsquedas, comentarios, avatares y sincronización del historial de reproducción.
- **Streaming directo y rendimiento en consola:** descarga los manifiestos HLS y segmentos de YouTube directamente con `libcurl` sobre un pool `sceNet` de `4 MB`, muxeando video H.264 y audio ADTS AAC en tiempo real hacia `vts://`. Todos los hilos de descarga y muxing están aislados al **Núcleo 2** (`SCE_KERNEL_CPU_MASK_USER_2`) para mantener libres el **Núcleo 0** (render GXM a 60fps) y el **Núcleo 1** (`libmpv`/audio), junto con `192 MB` de heap (`_newlib_heap_size_user`), `2 MB` de stack y frecuencias de fábrica (`444 MHz` CPU, `222 MHz` GPU/Bus, `166 MHz` Xbar).

### Estructura del proyecto

| Ruta | Descripción |
|---|---|
| `CMakeLists.txt` | Configuración de compilación con CMake y VitaSDK (`VTTB00001`, `v02.20`) |
| `src/main.c` | Punto de entrada, configuración de heap, stack y frecuencias |
| `src/app.c` | Bucle principal, lectura de controles y ciclo de vida de módulos |
| `src/audio.c` | Síntesis y reproducción de efectos de sonido en `sceAudioOut` |
| `src/log.c` | Sistema de logs en `ux0:data/VitaTube/vitatube.log` y `debugnet` |
| `src/auth/auth.c` | Autenticación Google OAuth 2.0 Device Flow y persistencia de tokens |
| `src/innertube/innertube.c` | Cliente directo de YouTube InnerTube (feeds, Shorts, búsqueda, comentarios, streams y watchtime) |
| `src/ui/home.c` | Interfaz gráfica `vita2d`, reproductor, vistas de Shorts (normal y vertical), spinner de buffer e íconos |
| `src/youtube/youtube.c` | Capa de alto nivel para catálogo, configuración, suscripciones, ratings y streams |
| `src/youtube/history.c` | Persistencia del historial local (`history.dat`) |
| `src/network/http.c` | Cliente HTTP/HTTPS (`libcurl` / `SceHttp`), pool paralelo HLS en Núcleo 2 y muxer MPEG-TS en C |
| `src/player/video_player.c` | Reproductor `libmpv` GXM + `SceVideodec`, protocolo `vts://` y detección de rebuffering |
| `assets/` | Ícono, recursos del LiveArea e íconos de botones de PS Vita |
| `build/vita-media/` | Cabeceras (`include/`) y librerías estáticas (`lib/`) de `libmpv`, `FFmpeg` y `jansson` |
| `deploy.sh` | Script auxiliar para compilar y enviar el binario a la consola por FTP |

---

## Instalación y uso

1. Descarga o compila `VitaTube.vpk`.
2. Instala el `.vpk` en tu PS Vita usando **VitaShell**.
3. Conecta la PS Vita a una red Wi-Fi (con la fecha y hora correctas en la consola para HTTPS/TLS) e inicia **VitaTube**.
4. Opcionalmente, entra a **Configuración → Cuenta de Google OAuth 2.0** para vincular tu cuenta y disfrutar de tu feed personalizado, suscripciones, Shorts e historial sincronizado.

---

## Controles

### Navegación general

| Entrada | Acción |
|---|---|
| D-pad | Mover foco por tarjetas, barra lateral y opciones (con scroll infinito en Inicio) |
| Cruz (`×`) | Reproducir video / entrar a sección / cambiar ajuste |
| Triángulo (`△`) | Volver / cerrar resultados de búsqueda o teclado |
| Cuadrado (`□`) | Borrar historial (en Biblioteca) / borrar carácter (en búsqueda) |
| `Select` | Abrir pantalla de búsqueda |
| `Start` | Confirmar búsqueda (en teclado) / salir de VitaTube |
| Táctil frontal | Abrir/ocultar barra lateral, navegar tarjetas, tocar búsqueda o perfil |
| Táctil trasero | Deslizar arriba/abajo para desplazar las filas de videos |

### Reproductor

| Entrada | Acción |
|---|---|
| D-pad | Moverse entre barra de progreso, controles y carrusel de relacionados (`±10 s` en la barra de progreso) |
| Cruz (`×`) | Mostrar controles (si están ocultos), pausar/reanudar o activar el botón seleccionado (incluye lista de calidades en Ajustes) |
| Círculo (`○`) / Triángulo (`△`) | Cerrar menú superpuesto o detener video y volver al catálogo |
| Cuadrado (`□`) | Mostrar u ocultar los controles en pantalla |
| `L` / `R` | Retroceder / adelantar `10 s` |
| Táctil frontal | Tocar el video para pausar/reanudar, tocar la barra de progreso para saltar al tiempo deseado, o tocar botones y relacionados |

### Shorts

| Entrada | Acción |
|---|---|
| D-pad Arriba / Abajo | Cambiar al Short anterior / siguiente (se adapta automáticamente al girar en modo vertical) |
| D-pad Izquierda / Derecha | Navegar entre barra lateral y botones de acción (Suscribirse, Play/Pausa, Like, Dislike, Comentarios, Compartir) |
| Cruz (`×`) | Ejecutar acción seleccionada (o reintentar en caso de error) |
| Cuadrado (`□`) | Abrir / cerrar panel de comentarios |
| `Start` o `L + R` | Alternar entre **vista normal** y **pantalla completa (modo teléfono vertical)** |
| `Select` | En modo pantalla completa vertical: invertir la orientación (90° horario / antihorario) |

---

## Compilación

### Requisitos previos

1. **[VitaSDK](https://vitasdk.org)** instalado y con la variable de entorno `VITASDK` configurada (`CMakeLists.txt` requiere `$ENV{VITASDK}/share/vita.cmake`).
2. **CMake** `>= 3.16`, `make` (o Ninja) y el toolchain `arm-vita-eabi-gcc`.
3. **Dependencias precompiladas del repositorio** en `build/vita-media/` (incluidas en el repo y enlazadas por `CMakeLists.txt`):
   - `libmpv` con soporte de renderizado **GXM** (`mpv/render_gxm.h`, `libmpv.a`).
   - `FFmpeg` para Vita (`libavcodec.a`, `libavfilter.a`, `libavformat.a`, `libavutil.a`, `libswresample.a`, `libswscale.a`).
   - `jansson` (`libjansson.a`) para parseo JSON de OAuth e InnerTube.
4. **Puertos y librerías de VitaSDK** (instalables con `vdpm` / incluidos en VitaSDK):
   - `vita2d`, `curl`, `openssl` (`ssl`, `crypto`)
   - `libass` (`ass`), `harfbuzz`, `fribidi`, `freetype`
   - `libarchive` (`archive`), `bzip2` (`bz2`), `zstd`, `libpng` (`png16`), `zlib` (`z`), `libjpeg-turbo` (`jpeg`)
   - `debugnet`, `pthread`, `m` y stubs del sistema `Sce*` (`SceVideodec`, `SceAudiodec`, `SceCodecEngine`, `SceGxm`, `SceAppMgr`, `ScePgf`, `SceCommonDialog`, `SceDisplay`, `SceCtrl`, `SceTouch`, `SceAudio`, `ScePower`, `SceSysmodule`, `SceIofilemgr`, `SceNet`, `SceNetCtl`, `SceHttp`, `SceSsl`, `SceRtc`, `SceLibKernel`, `SceProcessmgr`).

### Generar el `.vpk`

Desde la raíz del proyecto (en Linux, WSL, MSYS2 o contenedor Docker con VitaSDK):

```bash
cmake -B build
cmake --build build -j4
```

Al finalizar se generarán `build/VitaTube.self` y `build/VitaTube.vpk`.

> **Importante:** si necesitas limpiar una compilación anterior, **no elimines la carpeta `build/vita-media/`**, ya que contiene los encabezados y librerías estáticas de `libmpv`, `FFmpeg` y `libjansson` que `CMakeLists.txt` necesita para enlazar.

### Despliegue rápido a la consola (opcional)

El script `deploy.sh` automatiza la compilación, la transferencia de `eboot.bin` y `assets/` por FTP y el lanzamiento mediante VitaCompanion:

```bash
VITA_IP=<IP_DE_TU_PS_VITA> ./deploy.sh
```

---

## Datos, logs y solución de problemas

Los datos locales se almacenan en `ux0:data/VitaTube/` (y la sesión OAuth en `ux0:data/vitatube/auth.json`):

| Archivo | Propósito |
|---|---|
| `ux0:data/vitatube/auth.json` | Tokens de sesión de Google OAuth 2.0 (`access_token` y `refresh_token`) |
| `ux0:data/VitaTube/config.ini` | Calidad máxima, FPS preferidos y autoplay |
| `ux0:data/VitaTube/history.dat` | Historial binario local de videos reproducidos |
| `ux0:data/VitaTube/searches.txt` | Últimas búsquedas realizadas |
| `ux0:data/VitaTube/stream.mp4` | Caché temporal de descarga progresiva del video actual |
| `ux0:data/VitaTube/vitatube.log` | Log de eventos, red y errores del reproductor |

| Síntoma | Causa / Solución |
|---|---|
| Muestra `"Sin conexion; mostrando inicio local"` | Revisa que la PS Vita tenga acceso a internet y que la fecha/hora de la consola esté sincronizada (requerido por HTTPS/TLS) |
| Error al vincular la cuenta con Google | Verifica tu conexión Wi-Fi y genera un nuevo código de dispositivo desde la pantalla de cuenta |
| `"No se pudo obtener el stream del video"` | YouTube no devolvió un flujo HLS/MP4 H.264 compatible para ese video; revisa `ux0:data/VitaTube/vitatube.log` |
| Un directo o video en 720p 60fps se detiene a cargar | Si tu conexión Wi-Fi tiene señal baja, cambia a `720p` (30fps) o `480p` desde la lista de calidades en Ajustes del reproductor |
| Error de CMake indicando `VITASDK no esta configurado` o falta `mpv`/`avcodec`/`jansson` | Exporta `VITASDK` en tu shell, instala los puertos de VitaSDK (`curl`, `openssl`, etc.) y verifica que `build/vita-media/include` y `build/vita-media/lib` sigan presentes |

---

## Créditos y licencias

- [VitaSDK](https://vitasdk.org) y [vita2d](https://github.com/xerpi/vita2d)
- [libmpv](https://mpv.io/) y [FFmpeg](https://ffmpeg.org/)
- [libcurl](https://curl.se/libcurl/), [OpenSSL](https://www.openssl.org/) y [Jansson](https://digip.org/jansson/)
- [cJSON](https://github.com/DaveGamble/cJSON)
