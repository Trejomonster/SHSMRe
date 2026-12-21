<h1 align="center">SHSMRe — Silent Hill: Shattered Memories PS2 Recompiled</h1>

<p align="center"><img src="docs/images/cover.jpg" alt="SHSMRe — Silent Hill: Shattered Memories PS2 Recompiled (Windows x64, Vulkan)"></p>

<p align="center">
  <a href="README.md">English</a> · <b>Español</b>
</p>

<p align="center">
  <img alt="Plataforma" src="https://img.shields.io/badge/Plataforma-Windows%20x64-0078D6?style=flat-square&logo=windows&logoColor=white">
  <img alt="Renderizador" src="https://img.shields.io/badge/Renderizador-Vulkan%201.2%2B-AC162C?style=flat-square&logo=vulkan&logoColor=white">
  <img alt="Objetivo" src="https://img.shields.io/badge/Objetivo-SLUS__218.99%20(USA)-1F6FEB?style=flat-square">
  <img alt="Licencia" src="https://img.shields.io/badge/Licencia-GPL--3.0-3DA639?style=flat-square">
</p>

> **Trae tu propia copia del disco.** Necesitas un volcado legal de *Silent Hill: Shattered Memories* para PlayStation 2, **edición USA (`SLUS_218.99`)** (`4,812,944` bytes, SHA-256 `1F2A60A386E4A4550E5A3E30D0BF2C2F88B4BD81D29213914855C5CA8F9AC5A2`).
> Este repositorio **no incluye ni distribuye imágenes de disco, código del juego, assets, BIOS ni ejecutables compilados del juego**, y tampoco facilita obtenerlos. Todo lo específico del juego se genera localmente en tu equipo a partir de tu propia copia.

## ¿Qué es esto?

La versión de PlayStation 2 de *Silent Hill: Shattered Memories* recompilada estáticamente en un programa nativo de Windows x64. **No es un emulador**: `ps2_recomp` traduce el ELF original MIPS R5900 (`SLUS_218.99`) a C++20 por adelantado, luego se compila de forma nativa y se enlaza con un runtime propio (`ps2xRuntime`) que incluye un renderizador **Vulkan** para el GS, correcciones de tiempo para altos FPS, controles nativos de PC, audio y barra LED para DualSense, y un launcher moderno en Win32/WebView2.

El proyecto sigue en desarrollo activo. Puede haber pequeños detalles visuales en escenas puntuales; mantén respaldos de tus Memory Cards (`mc0/`, `mc1/`) y estados guardados (`savestate_slot*.bin`).

## Qué añade

Resumen de funciones; consulta [FEATURES](docs/FEATURES.md) para el catálogo completo y todas las claves de `pc_settings.ini`.

- **Renderizador nativo Vulkan 1.2+ por hardware para el GS:** resoluciones internas comerciales (`Nativa`, `1366×768`, `1920×1080`, `2560×1440`, `3840×2160` y `AUTO` del monitor), relaciones de aspecto (`4:3`, `16:9`, `21:9`, `32:9`), nitidez AMD FidelityFX CAS, FXAA, filtrado anisotrópico hasta `16×`, sombras suaves, barra de estática/grano (`0–10`, donde `0` la desactiva), corrección de color y ajuste de FOV en gameplay.
- **Soporte nativo de altos FPS (hasta 240 FPS):** límites en `60`, `90`, `120`, `144`, `165`, `240 FPS` y sincronización automática con los Hz del monitor, con correcciones de delta-time reales (linterna encendida/apagada, animaciones de correr y giros de cámara).
- **Teclado y ratón + iconos dinámicos en 4× HD:** cámara libre 1:1 con el ratón, 19 acciones rebindables, controles contextuales para pantalla de título (`Enter`), diálogos Sí/No (`Click Izq`/`Click Der`), minijuegos de objetos (`Click Izq`/`Click Der`), cámara del celular (`Click Izq`/`Click Der`), cruceta de forcejeo (`↑/↓/←/→`) y ratón sincronizado en tiempo real con el menú de pausa en RAM. Los glifos e iconos cambian automáticamente entre **DualSense** y **Teclado/Ratón** en 4× HD (`Font_EUR` `1024×256` + iconos `128×128`).
- **Integración con Sony DualSense:** enrutamiento WASAPI del audio de llamadas, mensajes de voz, tonos al marcar números, grabadoras/notas de voz y alarma de enemigos del mundo congelado hacia el altavoz del DualSense (con fallback automático al dispositivo predeterminado de Windows si no hay DualSense conectado). La Lightbar sigue el estado de la linterna y se ilumina en verde al marcar ([Audio y DualSense](docs/AUDIO.md)).
- **Launcher nativo Win32/WebView2:** verificación legal SHA-256 obligatoria (`SLUS_218.99`, `SYSTEM.CNF`, `DATA.ARC`, `IGC.ARC`, `MODULES/` y `MOVIES/`), extractor ISO9660 integrado, pipeline automático de 4 etapas, 6 idiomas sincronizados directamente con el idioma del juego y configuración completa de Gráficos, Audio, Controles, Accesibilidad y Estados.
- **Menús y herramientas integradas en el juego:** menú PC de 5 pestañas (`F4` o Pausa > Opciones) con fuente y sonidos nativos y descripción dinámica de cada ajuste, gestor de 10 estados (`F5` congela el juego mientras eliges, `F7` carga rápida) y HUD de rendimiento (`F3`).

| ![Gameplay 4K Vulkan con HUD de rendimiento](docs/images/gameplay-4k.jpg) | ![Inspección de objetos con ratón e iconos HD](docs/images/puzzle-mouse.jpg) |
| :-----------------------------------------------------------------------: | :--------------------------------------------------------------------------: |
|             Resolución interna 4K · Vulkan · HUD a 165 FPS                |           Minijuego de objetos con cursor PC e iconos LMB/RMB en HD          |

| ![Iconos dinámicos 4× HD para Teclado y Ratón](docs/images/prompts-kbm.jpg) | ![Iconos dinámicos 4× HD para DualSense](docs/images/prompts-dualsense.jpg) |
| :-------------------------------------------------------------------------: | :-------------------------------------------------------------------------: |
|           Iconos dinámicos 4× HD — Teclado y Ratón                          |                 Iconos dinámicos 4× HD — DualSense                          |

<p align="center"><img src="docs/images/phone-camera.jpg" width="70%" alt="Cámara del celular renderizada en Vulkan"><br><sub>Cámara del celular con soporte de cursor de PC y clicks izquierdo/derecho</sub></p>

## Cómo empezar

### Inicio rápido (Windows x64)

1. Clona este repositorio:
   ```sh
   git clone https://github.com/Trejomonster/SHSMRe.git
   cd SHSMRe
   ```
2. Ejecuta **`start-windows.bat`** (o abre **`ShatteredMemoriesLauncher.exe`** desde el `.zip` de Releases). **No necesitas instalar manualmente Visual Studio, CMake, Git ni el Vulkan SDK**: si no están instalados, el launcher descarga automáticamente una toolchain portátil (`CMake + Ninja + llvm-mingw`) en `%LOCALAPPDATA%\SHSMRe\toolchain\`.
3. En la pestaña **Configuración** del launcher, selecciona tu propia imagen ISO/BIN o carpeta extraída de **`SLUS_218.99`** (o arrástrala sobre la ventana).
4. El launcher verifica el hash SHA-256 oficial, extrae el disco en `game_data/`, recompila `SLUS_218.99` a C++20 con `ps2_recomp` y compila `ps2EntryRunner.exe`.
5. Cuando esté listo, el botón **Jugar** se desbloquea con estética helada y abre el juego.

Para compilar manualmente por línea de comandos sin el launcher, requisitos y solución de problemas, consulta [BUILDING](docs/BUILDING.md).

## Pruebas y rendimiento

Medido en **Windows 11 x64 · NVIDIA GeForce RTX 4070** en los 10 slots de prueba (Fase A = estado inicial del guardado, Fase B = tras pulsar `Triángulo` para alternar la linterna, objetivo `240 FPS`):

| Slot | 1440p Antes (A / B) | 1440p Actual (A / B) | 4K Actual (A / B) |
| :--: | :-----------------: | :------------------: | :---------------: |
| 0    | 101.9 / 74.3 FPS    | **201.0 / 225.7 FPS** | **200.7 / 235.8 FPS** |
| 1    | 112.1 / 106.4 FPS   | **203.9 / 201.1 FPS** | **205.0 / 202.8 FPS** |
| 2    | 204.3 / 144.3 FPS   | **239.8 / 235.0 FPS** | **239.6 / 236.6 FPS** |
| 3    | 131.4 / 97.1 FPS    | **165.3 / 243.2 FPS** | **168.6 / 239.6 FPS** |
| 4    | 135.7 / 99.3 FPS    | **227.8 / 160.1 FPS** | **222.1 / 161.2 FPS** |
| 5    | 151.4 / 124.3 FPS   | **221.3 / 240.7 FPS** | **223.9 / 240.0 FPS** |
| 6    | 190.6 / 110.7 FPS   | **173.8 / 240.3 FPS** | **188.6 / 241.8 FPS** |
| 7    | 147.4 / 115.4 FPS   | **240.0 / 209.3 FPS** | **240.0 / 209.3 FPS** |
| 8    | 115.0 / 78.4 FPS    | **116.0 / 173.8 FPS** | **116.4 / 171.1 FPS** |
| 9    | 71.9 / 70.7 FPS     | **107.5 / 103.7 FPS** | **103.2 / 105.4 FPS** |

Las zonas muy densas (Slots 8A y 9) están limitadas actualmente por el coste del frontend GS (`~8.4–10.7 ms/frame`), mientras que la mayoría de los escenarios corren entre `165` y `240 FPS` tanto en 1440p como en 4K.

## Qué esperar

- Actualmente solo se soporta y verifica la **edición USA de PS2 (`SLUS_218.99`)**.
- Plataforma soportada: Windows x64 (`CPU con AVX2` + GPU Vulkan 1.2/1.3).
- Algunas zonas muy densas pueden bajar a `100–116 FPS` según el rendimiento monohilo de la CPU.
- Pueden existir diferencias menores respecto al hardware original de PS2 (bordes de sombras, transiciones FMV o modos de mezcla específicos).
- **Nunca** adjuntes ni compartas ISOs, `SLUS_218.99`, `DATA.ARC`, `IGC.ARC`, BIOS ni ejecutables compilados del juego en issues o pull requests.

## Cómo funciona por dentro

```text
Tu disco/ISO SLUS_218.99
        │
        ▼
  launcher/verifier (SHA-256 con BCrypt + extracción ISO9660)
        │
        ▼
  ps2_recomp + launcher/recomp_config/{config.toml, functions.csv}
  (10,595 funciones · 61,150 etiquetas · 51 stubs de runtime)
        │
        ▼
  C++20 generado (solo local, en .gitignore)
        + ps2xRuntime (backend Vulkan GS + EE/IOP/SPU2 + hooks SH:SM)
        │
        ▼
  Ejecutable nativo PC x64 (ps2EntryRunner.exe)
```

Consulta la documentación técnica (en inglés):

- [Índice de documentación](docs/README.md)
- [Arquitectura y diseño](docs/DESIGN.md)
- [Parches sobre PS2Recomp](docs/PS2RECOMP_PATCHES.md)
- [Funciones y ajustes](docs/FEATURES.md)
- [Controles e iconos dinámicos](docs/CONTROLS.md)
- [Audio y DualSense](docs/AUDIO.md)
- [Compilar desde código fuente](docs/BUILDING.md)

## Créditos y licencia

- **[PS2Recomp](https://github.com/ran-j/PS2Recomp)** por ran-j — recompilador estático, analizador, IOP y runtime base (GPL-3.0).
- **[PCSX2](https://github.com/PCSX2/pcsx2)** — referencia para el comportamiento de hardware PS2 (EE, GS, VU, SPU2).
- **[raylib](https://github.com/raysan5/raylib)**, **[GLFW](https://www.glfw.org/)**, **[Dear ImGui](https://github.com/ocornut/imgui)**, **[Vulkan](https://www.vulkan.org/)**, **[FFmpeg](https://ffmpeg.org/)** (LGPL) y **Microsoft Edge WebView2** — ver [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES.md).
- Estructura de documentación y transparencia inspiradas en [gta-sa-ps2-recompiled](https://github.com/batinium/gta-sa-ps2-recompiled).

Licenciado bajo **GNU GPL v3.0** ([LICENSE](LICENSE)). *Silent Hill* y *Silent Hill: Shattered Memories* son marcas registradas de Konami Digital Entertainment Co., Ltd. Juego original desarrollado por Climax Studios. Este proyecto es independiente, no oficial, sin fines de lucro y no está afiliado ni respaldado por Konami Digital Entertainment ni Climax Studios.

## Uso de IA

Por total apertura y transparencia: se utilizaron asistentes de IA de programación durante el desarrollo de **SHSMRe** para ayudar a escribir y refactorizar código C++ del runtime, shaders GLSL de Vulkan, hooks de ingeniería inversa, la interfaz del launcher Win32/WebView2 y esta documentación. Toda la dirección del proyecto, diseño de funciones, pruebas reales en los 10 estados guardados, validación visual/de audio (incluyendo altavoz y barra LED de DualSense) y decisiones de publicación han sido realizadas y verificadas por el mantenedor.

El recompilador base (`PS2Recomp`) y las librerías de terceros son trabajo de sus respectivos autores — ver [Créditos y licencia](#créditos-y-licencia).
