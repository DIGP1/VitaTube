# VitaTube

Un cliente homebrew de YouTube para PlayStation Vita escrito en C. Permite iniciar sesión con tu cuenta de Google, explorar Inicio, Tendencias, Suscripciones y Shorts, realizar búsquedas con sugerencias en vivo, leer comentarios y reproducir videos y transmisiones en directo directamente en la consola mediante `libmpv` y `FFmpeg` acelerados por GXM sobre `vita2d`.

> Proyecto homebrew no oficial, sin fines de lucro y sin afiliación con YouTube ni Google, desarrollado para la comunidad de PlayStation Vita. Utiliza la API de YouTube InnerTube, un servidor de Piped y un extractor configurados para consultar el catálogo y enviar el streaming de video hacia la consola.

| Inicio |
|---|
![Inicio](docs/screenshots/home.png)

| Búsqueda | Reproductor |
|---|---|
| ![Búsqueda](docs/screenshots/search.png) | ![Reproductor](docs/screenshots/player.png) |

| Directos (En vivo) | Configuración / Biblioteca |
|---|---|
| ![Directos](docs/screenshots/live.png) | ![Configuración](docs/screenshots/settings.png) |

| Shorts | Inicio de sesión (Google OAuth 2.0) |
|---|---|
| ![Shorts](docs/screenshots/shorts.png) | ![Inicio de sesión](docs/screenshots/login.png) |

| Suscripciones | Comentarios |
|---|---|
| ![Suscripciones](docs/screenshots/subscriptions.png) | ![Comentarios](docs/screenshots/comments.png) |

> **Nota para capturas nuevas:** agrega tus imágenes en `docs/screenshots/` con los nombres `shorts.png`, `login.png`, `subscriptions.png` y `comments.png` (o ajusta las rutas anteriores según tus archivos).

---

## Características

- **Inicio de sesión con Google (OAuth 2.0 Device Flow):** vincula tu cuenta de YouTube desde tu teléfono o PC usando el código en pantalla, con guardado de sesión y renovación automática de tokens.
- **Reproducción de videos y directos en PS Vita:** renderizado en pantalla completa (`960×544`) con `libmpv` (backend GXM) y `FFmpeg` integrado en `vita2d`. Detecta transmisiones en directo (`EN VIVO`), muestra espectadores, ajusta por defecto la calidad a `480p` en directos para mantener la fluidez y muestra pantalla de error de reproducción cuando falla un stream.
- **Shorts completos:** reproducción en bucle, seguimiento en tiempo real de Shorts vistos (evitando repetidos), avance rápido al siguiente Short, precarga en segundo plano, comentarios y modo vertical (*phone mode*).
- **Suscripciones, Likes y Comentarios:** consulta tu feed real de canales suscritos, lee comentarios con avatares de canal, da like/dislike y gestiona suscripciones.
- **Selector de calidad y autoplay:** permite elegir calidad máxima (`240p`, `360p`, `480p`, `720p`) tanto desde Configuración como al vuelo dentro del reproductor, además de activar/desactivar la reproducción automática.
- **Búsqueda estilo TV con sugerencias en tiempo real:** teclado en pantalla (`ABC` y `&123`), autocompletado en vivo mientras escribes e historial de las últimas 5 búsquedas guardadas.
- **Secciones integradas:**
  - **Inicio** y **Tendencias** con carga de miniaturas en segundo plano.
  - **Shorts** con precarga y navegación continua.
  - **Suscripciones** con tu feed de canales.
  - **Biblioteca** con historial persistente de videos reproducidos (con opción para vaciarlo).
  - **Configuración** para calidad y autoplay.
- **Interfaz híbrida (botones + táctil):** control completo con D-pad y botones, soporte táctil frontal (navegación, barra de progreso, pausa y carrusel de relacionados) y desplazamiento con el panel táctil trasero.
- **Retroalimentación sonora:** efectos de audio de navegación, selección y cancelación sintetizados por `sceAudioOut`.

---

## Cómo funciona

```text
Interfaz vita2d (C, src/ui/)
   ├── Autenticación (src/auth/)             ──▶  Google OAuth 2.0 (Device Flow)
   ├── Catálogo / Shorts / Subs / Comentarios──▶  YouTube InnerTube API (+ Piped)
   ├── Obtención de stream (H.264 / MP4)     ──▶  Extractor de streams (respaldo InnerTube / Piped)
   └── Reproducción (src/player/)            ──▶  libmpv (GXM) + FFmpeg + SceVideodec/AvPlayer
```

- **Autenticación y cuenta:** utiliza **OAuth 2.0 Device Flow** (`src/auth/`) para vincular cuentas de Google sin necesidad de introducir la contraseña en la consola, renovando el `access_token` automáticamente.
- **Metadatos y navegación:** consulta **YouTube InnerTube** (`src/innertube/`) y un servidor de **Piped** previamente configurado para obtener Inicio, Tendencias, Suscripciones, Shorts, resultados de búsqueda, sugerencias, comentarios, avatares y reporte de videos vistos.
- **Streaming de video:** cuando seleccionas un video, directo o Short, la app solicita un flujo compatible con la consola al **extractor** configurado (con respaldo directo desde InnerTube y Piped si el extractor no responde), descargando el flujo con `libcurl` / `SceHttp` y reproduciéndolo progresivamente mediante el protocolo interno `vts://` y `libmpv`.
- **Rendimiento en consola:** asigna `192 MB` de heap (`_newlib_heap_size_user`), `2 MB` de stack para hilos de decodificación (`_pthread_stack_default_user`) y configura frecuencias de trabajo de fábrica (`444 MHz` CPU, `222 MHz` GPU/Bus, `166 MHz` Xbar).

### Estructura del proyecto

| Ruta | Descripción |
|---|---|
| `CMakeLists.txt` | Configuración de compilación con CMake y VitaSDK (`VTTB00001`) |
| `src/main.c` | Punto de entrada, configuración de heap, stack y frecuencias |
| `src/app.c` | Bucle principal, lectura de controles y ciclo de vida de módulos |
| `src/audio.c` | Síntesis y reproducción de efectos de sonido en `sceAudioOut` |
| `src/log.c` | Sistema de logs en `ux0:data/VitaTube/vitatube.log` y `debugnet` |
| `src/auth/auth.c` | Flujo Google OAuth 2.0 Device Flow, polling y persistencia de tokens |
| `src/innertube/innertube.c` | Cliente InnerTube (Home, Tendencias, Shorts, Suscripciones, Búsqueda, Comentarios y extracción directa) |
| `src/vps/vps.c` | Cliente del extractor de streams para video MP4/H.264 |
| `src/ui/home.c` | Interfaz gráfica, vinculación de cuenta, Shorts, comentarios, teclado y overlay del reproductor |
| `src/youtube/youtube.c` | Capa de integración (InnerTube, Piped, suscripciones, ratings, historial y configuración) |
| `src/youtube/history.c` | Persistencia del historial de reproducción (`history.dat`) |
| `src/network/http.c` | Cliente HTTP/HTTPS con `SceHttp`, `SceSsl` y descargas con `libcurl` |
| `src/network/stream_api.c` | Cliente auxiliar para resolución de streams |
| `src/network/cJSON.c` | Parser JSON auxiliar |
| `src/player/video_player.c` | Reproductor basado en `libmpv` GXM, streaming en segundo plano, bucle y manejo de errores |
| `assets/` | Ícono y recursos del LiveArea empaquetados en el `.vpk` |
| `build/vita-media/` | Cabeceras (`include/`) y librerías estáticas (`lib/`) de `libmpv`, `FFmpeg` y `libjansson` para Vita |
| `deploy.sh` | Script auxiliar para compilar y enviar el binario a la consola por FTP |

---

## Instalación y uso

1. Descarga o compila `VitaTube.vpk`.
2. Instala el `.vpk` en tu PS Vita usando **VitaShell**.
3. Conecta la PS Vita a una red Wi-Fi e inicia **VitaTube**.
4. *(Opcional)* Abre el menú de cuenta para iniciar sesión con Google escaneando o ingresando el código en tu teléfono/PC y así habilitar tu feed personalizado y **Suscripciones**.
5. Navega por **Inicio**, **Shorts**, **Tendencias**, **Suscripciones** o **Biblioteca**, o abre la búsqueda con `Select` o el buscador superior.

---

## Controles

### Navegación general

| Entrada | Acción |
|---|---|
| D-pad | Mover foco por tarjetas, barra lateral y opciones |
| Cruz (`×`) | Reproducir video / entrar a sección / cambiar ajuste |
| Triángulo (`△`) | Volver / cerrar resultados de búsqueda o teclado |
| Cuadrado (`□`) | Borrar historial (en Biblioteca) / borrar carácter (en búsqueda) |
| `Select` | Abrir pantalla de búsqueda |
| `Start` | Confirmar búsqueda (en teclado) / salir de VitaTube |
| Táctil frontal | Abrir barra lateral (deslizar derecha), ocultarla (deslizar izquierda), cambiar fila (deslizar arriba/abajo), tocar búsqueda o perfil |
| Táctil trasero | Deslizar arriba/abajo para desplazar las filas de videos |

### Reproductor

| Entrada | Acción |
|---|---|
| D-pad | Moverse entre barra de progreso, barra de botones y carrusel de relacionados (y `±10 s` en la barra de progreso) |
| Cruz (`×`) | Mostrar controles (si están ocultos) o activar botón / pausar y reanudar |
| Círculo (`○`) / Triángulo (`△`) | Cerrar menú superpuesto o detener video y volver al catálogo |
| Cuadrado (`□`) | Mostrar u ocultar los controles en pantalla |
| `L` / `R` | Retroceder / adelantar `10 s` |
| Táctil frontal | Tocar el video para pausar/reanudar, tocar la barra de progreso para saltar al tiempo deseado, o tocar botones y relacionados |

### Shorts

| Entrada | Acción |
|---|---|
| D-pad Arriba / Abajo | Cambiar al Short anterior / siguiente |
| D-pad Izquierda / Derecha | Navegar entre barra lateral y botones de acción (Suscribirse, Play/Pausa, Like, Dislike, Comentarios, Modo vertical) |
| Cruz (`×`) | Ejecutar acción seleccionada (o reintentar en caso de error) |
| Cuadrado (`□`) | Abrir / cerrar panel de comentarios |
| `L` / `R` | Dar Like / Suscribirse al canal |

---

## Compilación

### Requisitos previos

1. **[VitaSDK](https://vitasdk.org)** instalado y con la variable de entorno `VITASDK` configurada (`CMakeLists.txt` requiere `$ENV{VITASDK}/share/vita.cmake`).
2. **CMake** `>= 3.16`, `make` (o Ninja) y el toolchain `arm-vita-eabi-gcc`.
3. **Dependencias precompiladas del repositorio** en `build/vita-media/` (ya incluidas en el repo y enlazadas directamente por `CMakeLists.txt`):
   - `libmpv` con soporte de renderizado **GXM** (`mpv/render_gxm.h`, `libmpv.a`).
   - `FFmpeg` para Vita (`libavcodec.a`, `libavfilter.a`, `libavformat.a`, `libavutil.a`, `libswresample.a`, `libswscale.a`).
   - `jansson` (`libjansson.a`) para parseo JSON de OAuth e InnerTube.
4. **Puertos y librerías de VitaSDK** (instalables con `vdpm` / incluidos en VitaSDK):
   - `vita2d`
   - `curl`, `openssl` (`ssl`, `crypto`)
   - `libass` (`ass`), `harfbuzz`, `fribidi`, `freetype`
   - `libarchive` (`archive`), `bzip2` (`bz2`), `zstd`, `libpng` (`png16`), `zlib` (`z`), `libjpeg-turbo` (`jpeg`)
   - `debugnet`, `pthread`, `m` y stubs del sistema `Sce*` (`SceVideodec`, `SceAudiodec`, `SceCodecEngine`, `SceGxm`, `SceAppMgr`, `ScePgf`, `SceCommonDialog`, `SceDisplay`, `SceCtrl`, `SceTouch`, `SceAudio`, `ScePower`, `SceSysmodule`, `SceIofilemgr`, `SceNet`, `SceNetCtl`, `SceHttp`, `SceSsl`, `SceRtc`, `SceLibKernel`, `SceProcessmgr`).

### Generar el `.vpk`

Desde la raíz del proyecto (en un entorno donde `VITASDK` esté cargado, como Linux, WSL, MSYS2 o contenedor Docker con VitaSDK):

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
| `ux0:data/VitaTube/config.ini` | Calidad máxima, autoplay y configuración activa |
| `ux0:data/VitaTube/history.dat` | Historial binario de videos reproducidos |
| `ux0:data/VitaTube/searches.txt` | Últimas búsquedas realizadas |
| `ux0:data/VitaTube/stream.mp4` | Caché temporal de descarga progresiva del video actual |
| `ux0:data/VitaTube/vitatube.log` | Log de eventos, red y errores del reproductor |

| Síntoma | Causa / Solución |
|---|---|
| Muestra `"Sin conexion; mostrando inicio local"` | Revisa que la PS Vita tenga acceso a internet y la fecha/hora de la consola esté sincronizada (requerido por HTTPS/TLS) |
| Error al vincular la cuenta con Google | Verifica tu conexión Wi-Fi y vuelve a generar un nuevo código de dispositivo desde la pantalla de cuenta |
| `"No se pudo obtener el stream del video"` | Ni el extractor ni el respaldo pudieron resolver un flujo compatible (H.264/MP4); revisa `ux0:data/VitaTube/vitatube.log` |
| Un directo se entrecorta | Reduce la calidad a `360p` o `240p` desde el botón de ajustes dentro del reproductor |
| Error de CMake indicando `VITASDK no esta configurado` o falta `mpv`/`avcodec`/`jansson` | Exporta `VITASDK` en tu shell, instala los puertos de VitaSDK (`curl`, `openssl`, etc.) y verifica que `build/vita-media/include` y `build/vita-media/lib` sigan presentes |

---

## Créditos y licencias

- [VitaSDK](https://vitasdk.org) y [vita2d](https://github.com/xerpi/vita2d)
- [libmpv](https://mpv.io/) y [FFmpeg](https://ffmpeg.org/)
- [libcurl](https://curl.se/libcurl/), [OpenSSL](https://www.openssl.org/) y [Jansson](https://digip.org/jansson/)
- [Piped](https://github.com/TeamPiped/Piped) y [cJSON](https://github.com/DaveGamble/cJSON)
