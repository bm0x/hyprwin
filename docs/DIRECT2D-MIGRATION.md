# Migración a Direct2D / DirectWrite

Estado: **plan**. Código aún no migrado (hyprbar ~570 líneas, hyprshell ~1990, settings ~450, GDI/controles Win32).

## Arquitectura objetivo
```
src/ui/
  Tokens.hpp        colores, radios, espaciado, curvas (guía de diseño)
  Theme.cpp         carga theme:* → tokens semánticos
  Renderer.cpp      D2D1 factory, device context, DirectWrite, DPI por ventana
  Animator.cpp      timeline + bezier, tick por vsync (reduce-motion)
  Widgets.cpp       Button, Toggle, Slider, Tab, Card, Tooltip, Menu...
  Surface.cpp       ventana layered/DirectComposition (swap chain flip, alfa premultiplicado)
```
- Render: `ID2D1DeviceContext` sobre `IDXGISwapChain1` + DirectComposition (transparencia, esquinas redondeadas, sombras con efecto `Shadow`).
- Texto: DirectWrite con fallback de fuentes; fuente cargada desde recursos/`AddFontMemResourceEx` o `IDWriteInMemoryFontFileLoader` (no requiere instalarla).
- Toolchain: el build actual es MinGW-w64; headers `d2d1_1.h`, `dwrite_3.h`, `dcomp.h` están disponibles. Verificar en el primer spike; si falta algo, valorar CMake + clang-cl.

## Fases
1. **Spike (1–2 días)**: ventana D2D con texto DirectWrite y rectángulo redondeado animado en MinGW. Criterio: compila y corre a 60 fps.
2. **Núcleo `src/ui`**: Tokens, Renderer, Animator, tests de bezier/tokens (sin GPU).
3. **Settings** (más simple, más visible): reescritura con widgets propios + preview en vivo.
4. **Bar**: módulos, workspaces animados.
5. **Shell**: sidebar, consola, paleta de comandos.
6. **Core**: bordes/esquinas DWM y animación de ventanas (`SetWindowPos` interpolado o DWM thumbnails).
7. **Extras**: lanzador, OSD, notificaciones, onboarding.

## Fuente en el MSI
- Añadir `packaging/fonts/JetBrainsMonoNerdFont-*.ttf` (licencia OFL: incluir `OFL.txt` y mencionarla en `license.rtf`).
- En [hyprwin.wxs](../packaging/hyprwin.wxs): componente `<File Source="fonts\...ttf" />` en `[INSTALLFOLDER]\fonts`, **sin** instalar en `C:\Windows\Fonts` (evita requerir reinicio); la app la carga en memoria con DirectWrite.
- Opcional: checkbox del instalador para instalarla a nivel sistema.
- Impacto de tamaño: ~2–4 MB con 3 pesos (Regular, Medium, SemiBold).

## Riesgos
| Riesgo | Mitigación |
|---|---|
| Toolchain MinGW incompleta para D2D/DComp | Spike primero; plan B clang-cl |
| Rendimiento con varias barras/monitores | Renderizar solo en cambio (dirty), un device compartido |
| Regresiones | Mantener GDI hasta que cada superficie esté migrada; capturas comparativas |
| DPI mixto | Renderer por ventana con `GetDpiForWindow` |
