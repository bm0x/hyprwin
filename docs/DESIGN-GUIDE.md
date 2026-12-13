# Hyprwin – Guía de diseño (estricta)

Principio rector: **bonito y comprensible a la vez**. Estética Hyprland (oscura, redondeada, acentos de color, minimalista, animada) con affordances claras para usuarios nuevos.
Toda UI (hyprbar, hyprshell, settings, menús, OSD, notificaciones) DEBE consumir estos tokens. Prohibido usar valores literales fuera del módulo de tokens (`src/ui/Tokens.hpp`).

## 1. Principios
1. **Consistencia**: un solo sistema de tokens; cero colores/medidas sueltas.
2. **Descubribilidad**: toda acción tiene etiqueta o tooltip y su atajo visible.
3. **Feedback inmediato**: hover, press, foco y cambios de estado siempre animados (≤200 ms).
4. **Calma visual**: máximo 1 color de acento activo; el resto neutros.
5. **Accesible**: contraste ≥ 4.5:1 en texto, foco visible, todo operable por teclado, opción "reducir movimiento".
6. **Progresivo**: defaults sensatos para novatos; opciones avanzadas ocultas tras "Avanzado" y la config `.conf`.

## 2. Color
Tokens semánticos (cada tema los define; los 7 temas actuales se mapean a ellos):

| Token | Uso |
|---|---|
| `bg.base` | Fondo de shell/ventanas propias |
| `bg.surface` | Tarjetas, paneles (base +4% luz) |
| `bg.elevated` | Menús, popups, OSD (base +8%) |
| `fg.primary` | Texto principal |
| `fg.secondary` | Texto secundario (≥4.5:1) |
| `fg.disabled` | Deshabilitado |
| `accent` | Elemento activo, foco, borde de ventana activa |
| `accent.fg` | Texto sobre accent |
| `border.subtle` | Divisores (fg a 12% alfa) |
| `border.active` / `border.inactive` | Bordes de ventanas tiladas |
| `state.ok` / `warn` / `error` | Estados |
| `overlay.hover` / `overlay.press` | Blanco/negro a 8% / 14% alfa |

Reglas: acento solo en estado activo/foco/CTA; nunca texto gris sobre gris < 4.5:1; temas oficiales: tokyonight (default), catppuccin, gruvbox, dracula, nord, everforest.

## 3. Tipografía
- Fuente: **JetBrainsMono Nerd Font** (empaquetada en el MSI; fallback: Cascadia Mono → Consolas).
- Render: DirectWrite, ClearType/grayscale AA, subpixel positioning.

| Rol | Tamaño | Peso |
|---|---|---|
| Título de vista | 18 px | SemiBold |
| Sección | 14 px | SemiBold |
| Cuerpo | 13 px | Regular |
| Secundario / caption | 11 px | Regular |
| Barra | 12 px | Medium |

Iconos: glifos Nerd Font (no bitmaps). Interlineado 1.4. Todo escalado por DPI del monitor.

## 4. Espaciado, forma y elevación
- Rejilla base **4 px**; escala: 4, 8, 12, 16, 24, 32.
- Radios: `sm` 6 (botones, chips), `md` 10 (tarjetas), `lg` 14 (paneles, popups), ventanas tiladas 10 (DWM).
- Bordes 1 px `border.subtle`; el foco usa 2 px `accent`.
- Elevación: sombra suave (blur 16–24, alfa 35%) solo en popups/OSD; las tarjetas usan color, no sombra.
- Tamaños mínimos de objetivo clicable: 28×28 px.
- Barra: alto 32 px (default), márgenes flotantes 8 px, radio `lg`, opcional pegada al borde.

## 5. Movimiento
| Tipo | Duración | Curva |
|---|---|---|
| Hover/press | 100 ms | easeOut |
| Cambio de estado (toggle, tab) | 160 ms | easeOutCubic |
| Aparición de popup/OSD | 180 ms (fade + 8 px slide) | easeOutQuint |
| Mover/redimensionar ventana tilada | 220 ms | bezier `0.05,0.9,0.1,1.05` (estilo Hyprland) |
| Cambio de workspace | 260 ms slide | easeInOut |

Reglas: animar solo `opacity`, `transform`, `color`; 60 fps objetivo (vsync por DirectComposition); respetar "reducir movimiento" (→ fade de 80 ms o instantáneo). Curvas configurables en conf: `animations:bezier`, `animations:enabled`.

## 6. Componentes
Cada uno con estados: normal, hover, pressed, focus, disabled.
- **Botón** (primario = accent, secundario = surface, ghost), **Toggle/switch**, **Slider** (con valor visible), **Dropdown**, **Campo numérico**, **Selector de color** (rueda + hex + muestras del tema), **Tab/pill**, **Tarjeta**, **Tooltip** (500 ms de retardo), **Menú** (elevated, atajos alineados a la derecha), **Toast/notificación**, **OSD**, **Chip de workspace** (activo = accent relleno; ocupado = punto; vacío = tenue).

## 7. Superficies
- **Bar**: izquierda = workspaces + ventana activa; centro = reloj; derecha = layout, red, volumen, batería, bandeja. Módulos configurables.
- **Shell**: sidebar de navegación + contenido; la consola es una vista más, con paleta de comandos y autocompletado visual.
- **Settings**: tarjetas por sección, búsqueda, vista previa en vivo, botón "Restablecer"; modo Básico/Avanzado.
- **Ventanas tiladas**: borde 2 px activo (`accent`) / 1 px inactivo, esquinas redondeadas, gaps 8/16.
- **Lanzador, cheatsheet, OSD, notificaciones**: `bg.elevated`, radio `lg`, centrados o esquina superior derecha.

## 8. Usabilidad para nuevos usuarios
- Asistente de primera ejecución (tema → layout → gaps → barra), con vista previa.
- Cheatsheet de atajos con `Super+/` generado de la config.
- Textos claros ("Espacio entre ventanas" junto al nombre técnico `gaps_in`).
- Todo cambio es reversible y se aplica en vivo; errores de config se muestran con la línea afectada.
- Idiomas: es/en con tabla de cadenas.

## 9. Checklist de revisión (PR de UI)
- [ ] Solo tokens, sin literales
- [ ] Estados hover/press/focus/disabled
- [ ] Contraste verificado en los 6 temas
- [ ] Teclado completo y foco visible
- [ ] Correcto a 100/150/200% DPI
- [ ] Respeta "reducir movimiento"
- [ ] Captura antes/después adjunta (`tools/capture.ps1`)
