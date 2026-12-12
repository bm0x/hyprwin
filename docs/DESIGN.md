# Diseño de Hyprwin

## 1. Tesis

Hyprland es tres cosas a la vez: un compositor Wayland, un gestor de ventanas
en mosaico y una plataforma de configuración y extensibilidad. En Windows la
primera pieza no es replicable (DWM es obligatorio y no se reemplaza), pero las
otras dos sí: se pueden construir en user space sobre las APIs Win32.

Hyprwin conserva el "sentido" del proyecto original -tiling dinámico,
configuración declarativa, IPC scriptable, layouts intercambiables, plugins y
eyecandy- aceptando una diferencia fundamental: **no somos el compositor**.

## 2. Principios

1. **El usuario manda**: todo comportamiento es configurable; nada hardcodeado.
2. **Scriptable**: si se puede hacer con un atajo, se puede hacer por IPC.
3. **Layouts como ciudadanos de primera**: dwindle y master hoy; monocle y
   scrolling son implementaciones del mismo contrato.
4. **Núcleo puro y testeable**: la geometría y las reglas no tocan Win32; la
   plataforma vive en un borde pequeño y explícito.
5. **Degradar con dignidad**: si una API es indocumentada o cambia entre
   versiones, el sistema sigue funcionando sin esa mejora.
6. **Seguridad por aislamiento**: el código de terceros (widgets, plugins) se
   contiene y se limita en capacidades; no se "sanea" a ciegas.
7. **Rendimiento**: retile barato y sin animaciones que bloqueen el hilo de UI.

## 3. Qué se hereda y qué cambia

| Hyprland | Hyprwin | Nota |
|---|---|---|
| compositor Wayland (aquamarine) | DWM (no reemplazable) | solo gestionamos ventanas |
| salida DRM/KMS | DXGI / DWM | sin acceso directo a la composición |
| libinput | Raw Input / hooks / `RegisterHotKey` | fase 0: hotkeys |
| `wl_event_loop` (epoll) | message loop de Win32 | IOCP en fases futuras |
| socket Unix de IPC | named pipe `\\.\pipe\hyprwin` | protocolo de texto |
| inotify para config | `ReadDirectoryChangesW` | fase 1 |
| XWayland | no aplica | clientes nativos Win32 |
| sesión systemd | carpeta de inicio / Task Scheduler | distribución |
| plugins `.so` | DLL / `cdylib` con ABI C | fase 3 |
| config Lua | clave=valor → Lua | fase 0 → fase 3 |
| barra del ecosistema (waybar) | barra propia (`hyprbar`) | UI nuestra |
| layouts (dwindle, master, ...) | mismo concepto, geometría portada | BSD-3-Clause |

## 4. Arquitectura

```
+--------------------------------------------------------------+
| hyprwin.exe (core)                                           |
|                                                              |
|  Win32 events --> hooks (SetWinEventHook), hotkeys            |
|        |                                                     |
|  +-----v--------+   +-----------+   +----------------------+  |
|  | WindowManager |   | IpcServer |<--+ \\.\pipe\hyprwin     |  |
|  |  reglas       |   +-----+-----+   +----------------------+  |
|  |  workspaces   |         |                    ^             |
|  +-----+---------+   dispatch msg               |             |
|        |                                       |             |
|  +-----v--------+                       +-------+--------+    |
|  | LayoutEngine | dwindle / master      | hyprwinctl     |    |
|  +-----+--------+                       +----------------+    |
+--------|-----------------------------------------------------+
         | SetWindowPos / DWM attrs         named pipe
+--------v---------+              +----------------------------+
| ventanas de apps |              | hyprbar / hyprwin-settings |
+------------------+              |  barra, menús, opciones    |
                                  |  + WebView2 por widget     |
                                  +----------------------------+
```

Regla de oro: **el layout no conoce HWND**. `src/core` es C++ puro y se testea
sin Windows. En fase 0, `src/main.cpp` actúa de adaptador Win32; en fase 1 se
mueve a `src/platform/win32`.

## 5. Módulos

- `src/core/Geometry.hpp`: tipos geométricos puros.
- `src/core/Layout.hpp`: contrato `ILayout` (insertar/quitar/foco/arreglar) y
  factory por nombre.
- `src/core/DwindleLayout.hpp/.cpp`: árbol binario de tiling. Puerto de la
  geometría de `CDwindleAlgorithm` de Hyprland.
- `src/core/MasterLayout.hpp/.cpp`: columna master y stack, con `mfact`/`mcount`.
- `src/core/Config.hpp/.cpp`: parser `categoria:clave = valor`.
- `src/core/WidgetManifest.hpp/.cpp`: validación estática de paquetes de widgets
  (manifiesto, rutas contenidas, permisos, tamaño, symlinks).
- `src/ipc/IpcServer.hpp/.cpp`: servidor de named pipe con I/O solapado y
  apagado limpio.
- `src/main.cpp`: shell Win32 (fase 0). Se dividirá en módulos en fase 1.
- `tools/hyprwinctl.cpp`: cliente IPC.
- `tests/`: tests de layouts, config y validación de widgets.

## 6. Configuración

Fase 0/1: `hyprwin.conf` con sintaxis `categoria:clave = valor`, reutilizando
los nombres de Hyprland donde existe equivalente:

- `general:gaps_in`, `general:gaps_out` (y `general:gaps` como alias heredado)
- `general:tiling`, `general:layout`
- `dwindle:split_width_multiplier`
- `master:mfact`, `master:mcount`
- `windowrule:skip` (lista de procesos que nunca se mosaican)
- `bar:enabled`, `bar:edge` (`top|bottom|left|right`), `bar:size`
- `theme:bg`, `theme:fg`, `theme:accent`, `theme:bar_bg`, `theme:bar_fg`,
  `theme:bar_active` (colores `#RRGGBB`, `RRGGBB` o `rgb(r, g, b)`)

Dos formas de escribir opciones, según de quién son dueñas: las de runtime
(gaps, tiling, layout, master, workspace) viven en el proceso del core y se
cambian por IPC; las de archivo (barra y tema) se escriben en `hyprwin.conf`
con `updateConfigKeys`, que preserva comentarios y claves ajenas, y el core
las recoge en su sondeo de recarga. Ningún frontend mantiene estado propio
que el core no conozca.

Objetivo de fase 3: Lua embebida con la misma filosofía que la config actual de
Hyprland, sin prometer compatibilidad binaria de scripts.

## 7. IPC

- **API interna (`hyprwin_api.dll`)**: el core publica el estado vivo en
  memoria compartida y señala un evento con nombre en cada cambio; barra,
  shell y settings lo esperan en su bucle de mensajes
  (`MsgWaitForMultipleObjectsEx`) y reaccionan al instante, sin sondear. La
  misma DLL expone el envío de comandos al pipe para que los frontends no
  dupliquen el cliente.
- El pipe `\\.\pipe\hyprwin` sigue siendo la superficie externa
  (`hyprwinctl`, herramientas, scripts).

Protocolo de texto, una petición por conexión:

- `ping` → `pong`
- `version` → cadena de versión
- `dispatch <verbo>` → `ok` o error (`quit`, `toggle`, `focusnext`,
  `focusprev`, `layout dwindle|master|next`, `workspace <n>`,
  `movetoworkspace <n>`, `workspaceat <n> <x> <y>`)
- `getoption [clave]` / `setoption <clave> <valor>`: opciones en caliente
- `getmonitor <x> <y>`: workspace y layout del monitor bajo un punto de
  pantalla (lo usa cada barra para mostrar *su* monitor, no el enfocado)

Fase 3+: streaming de eventos y respuestas JSON equivalentes a
`hyprctl -j`.

## 8. Shell: barra, settings y menús

La "cara" del proyecto son procesos propios, no la taskbar de Explorer:

- `hyprshell.exe` **(hecho)**: la cara principal del sistema. Panel centrado
  en pantalla (`WS_POPUP | WS_THICKFRAME` + `WS_EX_TOOLWINDOW`: fuera del
  tiling y de Alt+Tab) dibujado con GDI double-buffered y tipografía
  monoespaciada. Arranca en **WELCOME**, una guía de qué se puede hacer
  (comandos, atajos, estado del core) separada de los menús de ajustes
  (SYSTEM / LAYOUT / THEME / WIDGETS / VIEW): el shell enseña, no configura y
  explica a la vez. Se abre al iniciar solo si no hay ninguna ventana activa y
  se retira en cuanto otra aplicación toma el foco (la bienvenida no tapa
  trabajo real); al enfocar el escritorio desnudo vuelve. **Esc y el botón de
  cerrar lo ocultan, no lo cierran**: vuelve con `Ctrl+Alt+S`, el menú de
  bandeja o su acceso directo, y solo `quit` detiene Hyprwin y restaura el
  escritorio. Instancia única por mutex; si `hyprshell.exe` falta o no arranca,
  el core cae en `hyprwin-settings.exe` (respaldo) y, si tampoco, avisa.
  `shell:hide_taskbar` / `shell:hide_desktop` ocultan taskbar e iconos de forma
  idempotente mientras el core corre y se restauran en la salida.
- **Reloj de escritorio**: segunda ventana del shell (`HyprwinClockWindow`,
  `WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT`, al fondo del
  z-order) que aparece cuando la bienvenida está oculta: hora grande y fecha
  con el mismo tema, para que el escritorio vacío no sea solo un fondo de
  pantalla. Nunca recibe clics ni aparece en Alt+Tab.
- `hyprbar.exe` **(hecho)**: una ventana por monitor en el borde configurado
  (`bar:edge`), dibujada con GDI (Direct2D queda para cuando haya animación
  que justifique el coste). Muestra workspaces 1..9 (clic → `dispatch
  workspaceat` sobre *su* monitor), layout (clic → ciclo), título de la
  ventana enfocada y reloj. `WS_EX_TOOLWINDOW | WS_EX_TOPMOST |
  WS_EX_NOACTIVATE`: no roba el foco ni aparece en Alt+Tab ni se mosaica.
  Menú contextual con settings, tiling, layout y salida.
- `hyprwin-settings.exe` **(hecho)**: panel de opciones; runtime por IPC y
  archivo por `updateConfigKeys`, con sondeo de estado cada segundo (que no
  pisa el texto mientras se edita) y selector de colores para el tema.
- **Reserva de espacio**: el core descubre las ventanas de clase
  `HyprwinBarWindow` y recorta el área de trabajo de ese borde antes de
  calcular el layout, así los ventanales no quedan debajo de la barra; se
  revisa en cada retile y en el sondeo de un segundo.
- Ocultado de la superficie de Explorer **en user space** (hecho):
  `shell:hide_taskbar` / `shell:hide_desktop` ocultan `Shell_TrayWnd` (y las
  secundarias) y los iconos del escritorio (`Progman` + `SHELLDLL_DefView`)
  mientras Hyprwin corre, re-aplicados de forma barata en el watchdog de un
  segundo, y restaurados en `WM_DESTROY`. Por defecto apagados, porque ocultar
  la taskbar oculta también la bandeja.
- Reemplazo de shell **opcional** (pendiente): registrar nuestro shell en
  `Winlogon\Shell` para que desaparezca la taskbar de Windows. Nunca por
  defecto: requiere modo de recuperación y salida de emergencia (`Ctrl+Alt+Q`)
  antes de habilitarse.
- Los menús son propios (bandeja + click derecho en la barra); los menús
  nativos de otras apps no se pueden sustituir.

## 9. Widgets

- **Paquete**: zip con `widget.conf` (manifiesto), `index.html`, assets.
- **Host**: un WebView2 por widget, incrustado en la barra o en ventanas
  flotantes. WebView2 (Chromium) está disponible de serie en Windows 10/11.
- **Autoría**: HTML/CSS/JS estándar. El widget no tiene acceso directo al
  sistema: habla con el host por `postMessage` y solo con las capacidades que
  declaró y se le aprobaron.
- **Instalación**: `hyprwinctl widget install <zip>` → validación estática →
  verificación de firma → consentimiento del usuario → instalación en
  `%APPDATA%\hyprwin\widgets\<name>`.
- **Temas**: variables CSS/JSON compartidas entre barra, menús, notificaciones y
  widgets, aplicadas a toda la UI propia.

## 10. Modelo de seguridad

Principio: **no se puede "sanear" JS arbitrario con garantías**. Se contiene:

1. **Validación estática** (implementada): manifiesto bien formado, `entry`
   relativo y contenido dentro del paquete, permisos de una allowlist, límite
   de tamaño y cantidad de archivos, rechazo de symlinks.
2. **Firma**: paquetes e índices de repositorio firmados (Ed25519). Un widget
   sin firma exige confirmación explícita y muestra su origen.
3. **Sandbox**: WebView2 aislado por widget, sin acceso a archivos, con CSP,
   red deshabilitada salvo permiso y sin puente nativo más allá del API.
4. **Capacidades mínimas**: el API del host expone datos de solo lectura y
   comandos allowlisted; nunca `eval` en el host ni punteros/objetos nativos.
5. **Aislamiento de procesos**: WebView2 ya corre en procesos separados; un
   widget comprometido no compromete al core.
6. **Rust donde suma**: los componentes de validación/firma/loader y los
   plugins nativos pueden escribirse en Rust (`cdylib` + ABI C). Rust reduce
   errores de memoria, pero la frontera de confianza sigue siendo el diseño del
   host.

Permisos admitidos hoy: `bar.left`, `bar.center`, `bar.right`, `ipc.dispatch`,
`ipc.events`, `notify`.

Lo que **no** se promete: detectar todo JS malicioso. Se contiene y se limita,
no se promete adivinar intenciones.

## 11. Decoración y animación

Lo que DWM permite: esquinas redondeadas y color de borde (Windows 11),
backdrops Mica/Acrylic para ventanas propias y overlays layered
click-through. Las animaciones de ventanas ajenas se limitan a movimientos
cortos; las propias (bordes, barra, notificaciones) sí pueden animarse con
DirectComposition. No se intentará interceptar el contenido de otras
aplicaciones.

## 12. Plugins

Fase 3: DLL (C++) o `cdylib` (Rust) con ABI C versionada. La API expone registro
de layouts, comandos de dispatch y callbacks de eventos. Un plugin no puede
tocar las estructuras internas del core; solo la ABI pública.

## 13. Reglas de código

- C++20, sin extensiones de compilador.
- Núcleo sin Win32; la plataforma queda aislada.
- Sin `using namespace` en headers; RAII para todos los handles.
- Tests para todo lo que sea testeable sin GUI.

## 14. Riesgos

| Riesgo | Impacto | Mitigación |
|---|---|---|
| UIPI: no se pueden manipular ventanas elevadas | alto | documentarlo; modo elevado opcional |
| APIs indocumentadas (escritorios virtuales) | medio | feature flags; degradar |
| DPI por monitor | medio | DPI awareness v2 desde el inicio |
| anti-cheat bloquea hooks | medio | usar APIs oficiales primero |
| divergencia Windows 10 / 11 | medio | feature detection |
| tormenta de eventos por retile | bajo | debounce con timer |
| widgets de terceros maliciosos | alto | validación + firma + sandbox + capacidades |
| shell reemplazada inestable | alto | opt-in, recuperación y salida de emergencia |

## 15. Licencia

Hyprland es BSD-3-Clause (Copyright (c) 2022-2026, vaxerski), lo que permite
reutilizar ideas y código manteniendo el aviso. Hyprwin se distribuye con la
misma licencia; ver `LICENSE`.
