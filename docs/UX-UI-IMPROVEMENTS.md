# Hyprwin – Propuesta de mejoras UX/UI

Análisis basado en el código (`hyprbar.cpp`, `hyprshell.cpp`, `hyprwinsettings.cpp`), `docs/ROADMAP.md` y las capturas de `build/shots/`.
Comparativa contra el ecosistema Hyprland (Waybar, Hyprpanel/AGS, Eww, rofi/wofi, hyprlock, swaync) y contra gestores tiling de Windows (Komorebi + YASB, GlazeWM + Zebar, FancyZones/PowerToys).

## 1. Estado actual (diagnóstico)

| Componente | Observación |
|---|---|
| **hyprshell** | Estética coherente (tema Nord/Tokyonight, monoespaciada, tabs tipo "pill"). Es una consola con tabs: potente pero poco descubrible; mucho espacio vacío; texto sin jerarquía ni iconos. |
| **hyprwin-settings** | Se ve como un formulario Win32 clásico (controles nativos grises, etiquetas con fondo gris, sin agrupación visual). **No respeta el tema** que la propia app define; es la pieza más inconsistente. |
| **hyprbar** | Barra por monitor, 4 bordes. Falta confirmar: workspaces clicables, tray, módulos, animaciones. |
| **Bandeja / menús** | Menús nativos de Windows; no tematizados. |
| **Feedback** | Sin notificaciones, OSD, ni animaciones de ventanas/workspaces. |

## 2. Comparativa

| Aspecto | Hyprland (Linux) | Komorebi/GlazeWM (Win) | Hyprwin hoy | Brecha |
|---|---|---|---|---|
| Barra con workspaces, reloj, tray, módulos | Waybar / Hyprpanel | YASB / Zebar | Barra básica | Módulos configurables, workspaces clicables |
| Animaciones (ventanas, workspaces, fade) | Bezier configurable | Limitadas | Ninguna | Alta |
| Bordes de ventana activa / esquinas redondeadas / blur | Sí | Borde de color (Komorebi) | No | Alta |
| Lanzador de apps | rofi / wofi | Externo | No | Alta |
| Notificaciones | swaync / mako | No | No | Media |
| OSD (volumen, brillo, layout) | Sí | No | No | Media |
| Configuración visual | hyprland-gui / nwg-look | Poca | Formulario Win32 | Alta |
| Atajos descubribles | Cheatsheets / `hyprctl binds` | Docs | Texto en consola | Media |
| Preview de layout | – | FancyZones (visual) | No | Media |
| Dispatchers/keybinds estilo `bind =` | Sí | Sí (whkd) | Parcial | Media |

## 3. Mejoras propuestas (priorizadas)

### P0 – Consistencia y base visual
1. **Design tokens únicos**: colores, radios, espaciados, tipografía en un solo módulo compartido por bar/shell/settings.
2. **Rediseñar `hyprwin-settings`**: dibujo propio (owner-draw/Direct2D) con el tema, tarjetas por sección (General, Layout, Barra, Tema), toggles tipo switch, sliders propios, selector de color real y **vista previa en vivo** (hoy son botones con hex).
3. **Bordes de ventana activa** (color de acento, inactivo atenuado) y esquinas redondeadas vía DWM (`DWMWA_WINDOW_CORNER_PREFERENCE`, `DWMWA_BORDER_COLOR`).
4. **Tipografía e iconos**: Nerd Font / Segoe Fluent Icons; jerarquía (título, secundario, énfasis).

### P1 – Interacción
5. **Barra**: workspaces como pastillas (activo/ocupado/vacío) clicables y con scroll; módulos izquierda/centro/derecha (ventana activa, layout, reloj, CPU/RAM, batería, red, volumen); hover y tooltips.
6. **Lanzador (Super+Space)**: búsqueda difusa de apps, comandos de hyprwinctl y ventanas abiertas.
7. **Paleta de comandos** en el shell con autocompletado visual (no solo Tab) y historial.
8. **Cheatsheet de atajos** (overlay mantenido con una tecla) generado desde la config.
9. **Menús tematizados** (bandeja y contextual) con owner-draw.

### P2 – Pulido
10. **Animaciones**: movimiento/redimensión de ventanas con easing (curvas bezier configurables), transición entre workspaces.
11. **OSD** al cambiar layout/workspace/volumen.
12. **Notificaciones propias** (toasts tematizados, historial).
13. **Preview de layout** al cambiar (mini-diagrama dwindle/master/monocle) y feedback visual al arrastrar/intercambiar ventanas.
14. **Onboarding** de primera ejecución (asistente: tema, layout, gaps, bar) en lugar de solo texto.
15. **Accesibilidad**: contraste mínimo en temas, navegación por teclado completa, DPI por monitor (ya en roadmap), reducción de movimiento.

### P3 – Plataforma
16. Widgets WebView2 (roadmap fase 2) con el mismo sistema de tokens, para que la comunidad construya módulos de barra.
17. Temas importables (JSON/conf) y galería.

## 4. Orden sugerido

1. Tokens + bordes/esquinas DWM (rápido, gran impacto visual).
2. Rediseño de settings con preview en vivo.
3. Barra modular + workspaces.
4. Lanzador y cheatsheet.
5. Animaciones, OSD y notificaciones.

## 5. Preguntas abiertas
- ¿Mantener Win32/GDI puro o migrar a Direct2D/DirectWrite para el render (necesario para animaciones y antialiasing de calidad)?
- ¿Prioridad: apariencia (rice) o usabilidad para usuarios nuevos?
- ¿Se quiere dependencia de fuentes externas (Nerd Font) o empaquetarla en el MSI?
