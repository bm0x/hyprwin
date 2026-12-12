# Roadmap

## Fase 0 - Semilla (hecha)

- [x] Layout dwindle con tests
- [x] Shell Win32 mínimo: hotkeys, tiling, restauración
- [x] Config clave=valor con nombres de Hyprland
- [x] IPC named pipe + `hyprwinctl`
- [x] Build verificado localmente con MinGW-w64 GCC 16.2 (CI de Windows pendiente)
- [x] Driver de build `build.cmd`: compilar, testear y empaquetar
- [x] Validación estática de paquetes de widgets con tests

## Fase 1 - MVP usable (en curso)

- [x] Layout master
- [x] `gaps_in` / `gaps_out` separados
- [x] Reglas por proceso (`windowrule:skip`)
- [x] Debounce de eventos
- [x] Cambio de layout en caliente (atajo + IPC)
- [x] IPC `getoption` / `setoption`
- [x] Layout monocle
- [x] Recarga de config al guardar
- [x] Workspaces por monitor (layout propio por workspace)
- [ ] Focus follows mouse
- [ ] Multi-monitor con DPI por monitor
- [ ] Watchdog
- [x] Icono de bandeja con menú
- [ ] Autostart
- [ ] Separar `src/platform/win32` del core

## Fase 2 - Shell y widgets (en curso)

- [x] `hyprbar`: barra propia en los 4 bordes, una ventana por monitor, con
      reserva de área de trabajo en el core
- [x] `hyprwin-settings`: panel de opciones visible (IPC para runtime,
      `hyprwin.conf` para barra y tema)
- [x] Sistema de temas compartido (`theme:*` en la config; barra y settings lo
      aplican; faltan notificaciones y widgets)
- [x] Menú contextual propio (barra) y bandeja (fase 1)
- [x] `hyprshell`: superficie de shell centrada (consola, ajustes, temas,
      widgets), instancia única, `Ctrl+Alt+S`, Esc oculta en vez de cerrar y
      fallback a `hyprwin-settings.exe`
- [x] Bienvenida separada de los ajustes: guía de comandos/atajos al arrancar
      sin ventana activa, oculta al enfocar otra aplicación y de vuelta al
      enfocar el escritorio
- [x] Reloj/fecha de escritorio estilizado cuando la bienvenida está oculta
- [x] Ocultado opcional de taskbar e iconos del escritorio (`shell:*`,
      restaurado al salir)
- [ ] Host de widgets con WebView2 (un sandbox por widget)
- [ ] Reemplazo de shell opcional con modo de recuperación (Winlogon\Shell;
      el ocultado en user space ya está hecho)

## Fase 3 - Plataforma y seguridad

- [ ] Firma Ed25519 de paquetes de widgets e índices de repositorio
- [ ] Sandbox WebView2 con CSP y API de capacidades
- [ ] Widgets instalables: `hyprwinctl widget install`
- [ ] Componentes de seguridad en Rust (validación/firma/loader)
- [ ] Plugins DLL / `cdylib` con ABI C versionada
- [ ] Config Lua compatible conceptualmente
- [ ] IPC con streaming de eventos y JSON
- [ ] Reglas de monitor y perfiles

## Fase 4 - Producto

- [x] Instalador MSI por usuario con WiX v3 (`build.cmd package`; sin
      administrador, desinstalación limpia) — queda abierto MSIX si se quiere
      distribuir por la Store
- [ ] Auto-actualización
- [ ] Documentación de usuario
- [ ] CI/CD y releases firmadas
