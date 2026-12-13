# Hyprwin

> La experiencia de Hyprland, nativa en Windows.

Hyprwin es una capa de gestión de ventanas en mosaico para Windows inspirada
en [Hyprland](https://hyprland.org): tiling dinámico, configuración declarativa,
IPC por línea de comandos, layouts intercambiables y una arquitectura pensada
para plugins.

No es un port de Hyprland ni reemplaza DWM: Windows mantiene su compositor y
Hyprwin se ejecuta en user space, encima de Win32.

## Estado (v0.3.0)

Suite nativa Direct2D/DirectWrite estilo Hyprland lista para entrega:

- [x] **Lanzador maestro (`Hyprwin.exe`)** e instalador MSI (`dist\hyprwin-0.3.0.msi`) con ejecutables internos aislados en `bin\` y tipografías empaquetadas (`JetBrainsMono Nerd Font` + `Microsoft Fluent UI System Icons`)
- [x] **Motor de layouts intercambiables**: `dwindle`, `master` y `monocle` (con tests unitarios), redimensionado en vivo con `Shift` + cursor / drag y exclusión automática de juegos y apps en pantalla completa
- [x] **Workspaces por monitor (1–9)** con recuperación tras reinicio, hot-plug HDMI seguro y bordes/esquinas DWM redondeadas con color de acento
- [x] **`hyprbar` (Direct2D + AppBar nativo)**: fecha/hora, workspaces con iconos reales de ventanas, isla de música (Spotify, navegadores y clientes YouTube Music) con tarjeta flotante animada, batería, bandeja de segundo plano en cuadrícula desplazable con menú contextual y **Centro de Control flotante** (Wi-Fi, Bluetooth, volumen/micrófono Core Audio, brillo WMI/DDC, multimedia y energía con confirmación)
- [x] **Dock flotante estilo macOS** con orden estable, iconos nativos, animaciones suaves y **Cajón de aplicaciones estilo Launchpad** (buscador + carpetas *Aplicaciones / Sistema / Desarrollo* + menú contextual)
- [x] **Buscador global Spotlight** (`Win+Espacio` / `Ctrl+Alt+Espacio`), **Mini explorador de escritorio** (`Ctrl+Alt+D`), **Reloj transparente** en escritorio y **Tarjeta de atajos** descartable
- [x] **`hyprshell` y `hyprwin-settings` unificados** en Direct2D con 6 presets oficiales (`tokyonight`, `catppuccin`, `gruvbox`, `dracula`, `nord`, `everforest`)
- [x] **Endurecimiento de seguridad local**: `PIPE_REJECT_REMOTE_CLIENTS`, DACLs de solo propietario en IPC y memoria compartida, `SetDefaultDllDirectories` y rutas absolutas en `System32`
- [x] **Optimización de batería**: repintado por cambio real en `hyprbar` y suspensión de escaneos en reposo en `Dock` y `hyprshell`
- [ ] Host de widgets WebView2 con firma Ed25519 (próxima fase)

Diseño completo en [docs/DESIGN.md](docs/DESIGN.md), guía visual en [docs/DESIGN-GUIDE.md](docs/DESIGN-GUIDE.md) y plan de fases en [docs/ROADMAP.md](docs/ROADMAP.md).

## Compilar

### Con `build.cmd` (recomendado)

Un solo script compila, testea y empaqueta. No necesita CMake ni Visual Studio,
solo un MinGW-w64 en `C:\hyprwin-tc` (o en el `PATH`):

```powershell
.\build.cmd            # compilar + todos los tests
.\build.cmd build      # solo compilar
.\build.cmd test       # compilar + tests
.\build.cmd package    # compilar + tests + dist\hyprwin-<ver>.msi
.\build.cmd get-wix    # descarga WiX v3 portable a tools\wix (una vez)
.\build.cmd clean      # borra build\ y dist\
```

Los binarios quedan en `build\` y el instalador en `dist\`.

### Con CMake

Requiere Windows 10 1703 o superior y Visual Studio 2022 (o clang-cl) con CMake.

```powershell
cmake -B build -G "Visual Studio 17 2022"
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

### Alternativa portable (sin instalar nada)

También compila con un MinGW-w64 portable (GCC 16, UCRT), sin instalar nada:
basta descomprimir el toolchain en una ruta **sin espacios** (limitación de
MinGW) y compilar a mano (`build.cmd` hace exactamente esto):

```powershell
# API interna compartida (debe compilarse primero)
g++ -std=c++20 -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -shared -Isrc `
    src\api\HyprwinApi.cpp -o build\hyprwin_api.dll `
    -Wl,--out-implib,build\libhyprwin_api.a

# core (cwd = hyprwin/)
g++ -std=c++20 -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Isrc `
    src\main.cpp src\ipc\IpcServer.cpp src\ipc\IpcClient.cpp src\core\Config.cpp `
    src\core\DwindleLayout.cpp src\core\Layout.cpp src\core\MasterLayout.cpp `
    src\core\MonocleLayout.cpp src\core\WidgetManifest.cpp `
    -o build\hyprwin.exe -ldwmapi -lshell32

# barra
g++ -std=c++20 -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Isrc `
    src\bar\hyprbar.cpp src\ipc\IpcClient.cpp src\core\Config.cpp `
    -o build\hyprbar.exe -lgdi32 -lshell32

# panel de settings
g++ -std=c++20 -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Isrc `
    src\settings\hyprwinsettings.cpp src\ipc\IpcClient.cpp src\core\Config.cpp `
    -o build\hyprwin-settings.exe -lcomctl32 -lcomdlg32 -lshell32

# superficie de shell (la cara del sistema)
g++ -std=c++20 -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -municode -mwindows -Isrc `
    src\shell\hyprshell.cpp src\ipc\IpcClient.cpp src\core\Config.cpp `
    src\core\WidgetManifest.cpp `
    -o build\hyprshell.exe -lcomdlg32 -lshell32 -lgdi32

# cliente y tests
g++ -std=c++20 -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -Isrc `
    tools\hyprwinctl.cpp src\ipc\IpcClient.cpp -o build\hyprwinctl.exe
g++ -std=c++20 -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -static -Isrc `
    tests\ConfigTest.cpp src\core\Config.cpp -o build\config_tests.exe
```

El flag `-static` enlaza el runtime de MinGW (libstdc++, libgcc, winpthread) dentro
del `.exe`: el binario queda autocontenido y solo depende de DLLs del sistema.
Sin `-static` necesitas el directorio `bin` del toolchain en el `PATH`.

## Ejecutar

```powershell
.\build\hyprwin.exe           # el core: tiling, workspaces, IPC, bandeja
.\build\hyprshell.exe         # la superficie de shell (o Ctrl+Alt+S con el core corriendo)
.\build\hyprbar.exe           # la barra (opcional, una ventana por monitor)
.\build\hyprwin-settings.exe  # panel de respaldo, solo si el shell no abre
```

`hyprshell.exe` es la cara del sistema: consola de comandos, ajustes, temas y
widgets en un panel centrado. **Esc o el botón de cerrar lo ocultan** (no lo
cierran): vuelve con `Ctrl+Alt+S`, con el menú de bandeja *Shell* o con su
acceso directo, y solo el comando `quit` detiene Hyprwin y restaura el
escritorio. Hay una única instancia: un segundo arranque enfoca la que ya
corre.

Copia `config/hyprwin.conf` al directorio actual si quieres personalizar el
comportamiento (gaps, layout, barra, tema):

```ini
general:tiling = true
general:layout = dwindle
bar:enabled = true
bar:edge = top          # top | bottom | left | right
bar:size = 30
theme:bar_bg = #16161e
theme:bar_active = #7aa2f7
# Opcional: ocultar taskbar e iconos mientras Hyprwin corre (se restauran al salir)
shell:hide_taskbar = false
shell:hide_desktop = false
```

| Atajo | Acción |
|---|---|
| `Ctrl+Alt+T` | Activar/desactivar tiling (restaura posiciones originales) |
| `Ctrl+Alt+L` | Cambiar layout (dwindle → master → monocle) |
| `Ctrl+Alt+1..9` | Cambiar de workspace en el monitor activo |
| `Ctrl+Alt+Shift+1..9` | Mover la ventana enfocada a un workspace |
| `Ctrl+Alt+Q` | Salir |
| `Ctrl+Alt+S` | Abrir/traer el shell (`hyprshell.exe`) |
| `Ctrl+Alt+←` / `Ctrl+Alt+→` | Foco anterior / siguiente |

## IPC

Mientras Hyprwin corre:

```powershell
.\build\hyprwinctl.exe ping
.\build\hyprwinctl.exe version
.\build\hyprwinctl.exe dispatch toggle
.\build\hyprwinctl.exe dispatch focusnext
.\build\hyprwinctl.exe dispatch layout master
.\build\hyprwinctl.exe dispatch layout next
.\build\hyprwinctl.exe dispatch workspace 2
.\build\hyprwinctl.exe dispatch movetoworkspace 3
.\build\hyprwinctl.exe dispatch workspaceat 2 960 10   # workspace del monitor bajo (x, y)
.\build\hyprwinctl.exe dispatch shell                  # abre la superficie de shell

# Opciones en vivo (lectura y escritura)
.\build\hyprwinctl.exe getoption
.\build\hyprwinctl.exe getoption general:gaps_in
.\build\hyprwinctl.exe setoption general:gaps_in 12
.\build\hyprwinctl.exe setoption general:layout master
.\build\hyprwinctl.exe getmonitor 960 10               # workspace/layout de ese monitor
```

## Empaquetar (MSI)

`build.cmd package` genera `dist\hyprwin-<ver>.msi` con
[WiX Toolset v3](https://wixtoolset.org) (nativo, sin .NET). La primera vez:

```powershell
.\build.cmd get-wix    # descarga los binarios portables a tools\wix
.\build.cmd package    # compila + tests + MSI
```

El instalador es **per-user** (va a `%LOCALAPPDATA%\Hyprwin`, no pide
administrador), instala los cinco ejecutables, `hyprwin.conf`, documentación y
accesos directos en el Menú Inicio, y desinstala limpio (carpeta, accesos y
`HKCU\Software\Hyprwin`). Los validates ICE38/ICE64/ICE91 de WiX pasan; los
ICE91 restantes son solo el aviso esperado de "instalación per-user".

Para cambiar la versión, edita `VERSION` al inicio de `build.cmd` (WiX exige
tres campos `mayor.menor.revisión`, y `0.2.0` ya ocupa el `0.x` del roadmap).

## Créditos

La semántica del layout dwindle y buena parte de la filosofía de diseño vienen
de [Hyprland](https://github.com/hyprwm/Hyprland), BSD-3-Clause,
Copyright (c) 2022-2026, vaxerski. Ver [LICENSE](LICENSE).
