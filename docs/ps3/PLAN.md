# Plan del port nativo a PS3

Estado al 2026-12-22. Este archivo es la referencia de trabajo: cada tarea tiene un responsable, los archivos que
puede tocar, lo que la bloquea y una prueba que decide si está terminada. Al cerrar una tarea se cambia su estado
aquí y se anota la prueba que la cerró.

**Objetivo:** el juego completo (menús, peleas, sonido, guardado) a velocidad correcta en una PS3 real, compilado
desde este repositorio y con los datos del disco del propio usuario.

**Meta intermedia:** una pelea 1P vs COM jugable en RPCS3, con imagen y sonido.

Estados: `hecha` · `en curso` · `lista` (se puede empezar) · `bloqueada`.

## 1. De dónde partimos

| Área | Situación comprobada |
|---|---|
| Compilación | 273 archivos del juego y 51 del port compilan; ~70 s en Docker |
| Menús | Título → Versus → personaje → mapa, correctos en RPCS3 |
| Carga de pelea | Se detiene en el primer banco de sonido: el archivo sigue en little-endian |
| Datos | Menús: conversiones sueltas. Pelea: solo lecturas parciales (`Port_ReadLe*`) en 19 archivos |
| Matemática | Todo por software salvo `gs_core.c`; `__floatdisf` está mal hecha |
| Gráficos | 2D por software y un backend RSX 2D. 3D: `GsGpu_DrawVu0/4/6` vacías, `GsVu1_Unpack` sin orden de bytes |
| Sonido | Un pitido de prueba. Sin efectos, música ni voces |
| Funciones ausentes | Ninguna; las del PC que no tienen sentido en PS3 están en `port/ps3/ps3absent.c`, con el motivo |
| PS3 real | Nada comprobado por nosotros |

## 2. Decisiones de arquitectura

1. **Los datos se convierten una vez, al cargarlos.** `Port_FileToNative` (`port/ps3/le/`) recibe cada archivo de
   pelea recién leído y lo pasa a orden nativo según su id. El código del juego lee normal. Las lecturas
   `Port_ReadLe*` de `src/battle` se retiran a medida que su archivo queda convertido: convertir dos veces fue justo
   el segundo cierre que arreglamos en el paso 1.
2. **Se prueba sin emulador siempre que se pueda.** Los convertidores son C byte a byte: `le_check` los pasa en el PC
   por todos los archivos del disco. RPCS3 tarda ~40 s en arrancar y solo admite una prueba a la vez.
3. **La versión de PC es la referencia.** Reproduce la pelea grabada con el mismo resultado que la consola (así
   consta en `docs/port/README.md`). Comparar su estado con el de PS3 indica qué dato está mal.
4. **Primero correcto, después rápido.** El float por software se conserva hasta poder comparar; luego se cambia y se mide.
5. **El 3D no emula la VU1.** Se siguen los tres shaders que ya existen (`vu0`, `vu4`, `vu6`), portados a Cg. El
   intérprete queda como respaldo y como referencia de imagen.
6. **Los flujos VIF de disco se convierten al cargar**, intercambiando sus palabras de 32 bits; el renderer los recibe
   nativos. Solo los paquetes GIF de píxeles siguen en little-endian.
7. **No se inventa lo que ya está resuelto.** El port de Vita (arielxflores/Tenkaichi3Decomp-Vita, misma base) ya
   resolvió float por hardware, renderer sin SDL y sonido: se consulta antes de diseñar. Misma licencia, AGPL-3.0;
   lo que se tome lleva su atribución.

## 3. Fases y tareas

### Fase 0 — Herramientas

| Id | Tarea | Agente | Depende | Terminada cuando | Estado |
|---|---|---|---|---|---|
| 0.1 | Compilación en Docker por carpeta y prueba desatendida (`port/ps3/dev/`) | principal | — | Compila y ejecuta con un comando cada una | hecha |
| 0.2 | Punto único de conversión y `le_check` | principal | — | Enlazado; el juego llama a `Port_FileToNative` | hecha |
| 0.3 | **PC de referencia** sin ventana en Docker: misma pelea de demostración, volcado de estado por tick | `ps3-referencia` | — | Dos ejecuciones dan el mismo volcado en los ticks 1, 60 y 300 | hecha |
| 0.5 | Reparar el build de PC de la rama actual (7 archivos no compilan desde el fork) | `ps3-referencia` | 0.3 | `BT3_REF=HEAD` da el mismo estado que `48d66c1` en los ticks 1, 60 y 300 | hecha |
| 0.4 | Volcado equivalente en PS3 y comparador que tenga en cuenta el orden de bytes | `ps3-referencia` | 0.3, 1.7 | Lista las variables distintas por nombre | hecha |

### Fase 1 — Cargar una pelea (sin exigir imagen)

| Id | Tarea | Archivos propios | Agente | Depende | Terminada cuando | Estado |
|---|---|---|---|---|---|---|
| 1.1 | Bancos de sonido: cabecera, sección HD y secuencias (0x14A-0x170, 0xBDA-0xD1B) | `le_snd.c`, `src/sys/snd.c` | `ps3-sonido` | 0.2 | `le_check` acepta todos los bancos | hecha |
| 1.2 | Personajes: modelos, huesos, texturas y animaciones BPE (0x590-0xBD9) y objetos (0xD1C-0xD47) | `le_chara.c`, lectores `bobj*`, `btl_obj*` | `ps3-datos` | 0.2 | `le_check` acepta los 161 personajes con todos sus trajes | hecha |
| 1.3 | Parámetros de luchador e IA (8-0x149) | `le_battle.c`, `btl_ai*`, `btl_char*` | `ps3-datos` | 0.2 | `le_check` acepta los 322 archivos | hecha |
| 1.4 | Scripts, HUD y efectos (6, 7, 0x1FF+, archivos comunes 2 y 3) | `le_battle.c`, `btl_script*`, `hud_*`, `eft_*` | `ps3-datos` | 0.2 | `le_check` los acepta y no queda `Port_ReadLe*` en sus lectores | hecha |
| 1.5 | Escenarios: geometría, colisión, rutas y animación (0x171-0x1C0) | `le_stage.c`, `stg*`, `col_*` | `ps3-datos` | 0.2 | `le_check` acepta todos los escenarios | hecha |
| 1.6 | Conversiones numéricas de 64 bits a float | `ps3softint.c`, `plat_libm.c` | `ps3-runtime` | — | Coinciden bit a bit con el PC en casos límite y al azar | hecha |
| 1.7 | **Integración:** la pelea carga y avanza | los anteriores | principal | 1.1-1.6 | 600 ticks de pelea en RPCS3 sin cerrarse | hecha (1.300 fotogramas a velocidad completa, casi sin dibujo) |
| 1.8 | Corregir diferencias de estado con el PC | según el hallazgo | `ps3-datos` | 0.4, 1.7 | Vida, posición y acción iguales en los ticks 1, 60 y 300 | hecha: demo de 1.353 ticks y una pelea entera hasta el KO, el resultado y la salida, 0 diferencias (rand incluido) |

### Fase 2 — Velocidad de la lógica

| Id | Tarea | Agente | Depende | Terminada cuando | Estado |
|---|---|---|---|---|---|
| 2.1 | Medir: ms por tick de lógica, por módulo | `ps3-runtime` | 1.7 | Tabla con las 20 funciones más caras | hecha (`docs/ps3/float.md`) |
| 2.2 | Estudio del float por hardware en el PPU: qué cambia respecto a la PS2 (truncado, sin infinitos) y qué hizo Vita | `ps3-runtime` | — | Informe con opción recomendada y prueba pequeña que compila | hecha |
| 2.3 | Aplicarlo al juego (ABI de todos los objetos a la vez) | `ps3-runtime` | 1.8, 2.2 | Pelea completa; divergencia frente al PC medida y aceptada | hecha: `BT3_FLOAT=exact`; lógica de la demo de 10,8 a 1,7 ms en RPCS3, idéntica al PC bajo qemu. Falta la consola. En RPCS3 la pelea se aparta del PC (redondea distinto): comparar estados allí con `soft` |
| 2.4 | VU0 (matrices y vectores) con AltiVec | `ps3-runtime` | 2.3 | Solo si hace falta: la lógica ya usa 11-15 ms de los 33 de cada imagen en RPCS3 | sin urgencia: tras 2.3 la lógica usa 2-3 ms |

### Fase 3 — Gráficos 3D

| Id | Tarea | Agente | Depende | Terminada cuando | Estado |
|---|---|---|---|---|---|
| 3.1 | VIF/VU1 en big-endian: desempaquetado e intérprete | `ps3-render` | — | Mismo resultado que un PC con los mismos paquetes | hecha |
| 3.2 | Shaders `vu0`, `vu4`, `vu6` y `gs` en Cg, compilados con `cgcomp` | `ps3-render` | — | Compilan y caben en los límites del RSX | hecha |
| 3.3 | Base del backend 3D: destinos, profundidad, caché de texturas y anillo de vértices | `ps3-render` | 3.1, 3.2 | Escenario y luchadores visibles y texturizados | hecha |
| 3.4 | Mezclas, máscaras, contorno, sombras y transparencias | `ps3-render` | 3.3 | Capturas equivalentes a las del PC en 6 escenas | hecha: contorno, sombra y transparencias; comparadas con el PC en la pelea de demostración, no en 6 escenas. Solo en RPCS3 |
| 3.5 | Posprocesado: profundidad como textura, brillo, desenfoque | `ps3-render` | 3.4 | Igual, en escenas con ataques especiales | hecha en RPCS3: niebla, brillo, desenfoque y fundidos. Falta la consola: leer la profundidad como color es lo que más puede fallar allí |
| 3.6 | HUD, pantalla dividida y panorámica | `ps3-render` | 3.4 | Barra, retratos y textos en su sitio en 4:3 y 16:9 | hecha en RPCS3: HUD, pausa, KO y resultado como en el PC, a 720p, en 16:9, 4:3 y pantalla dividida. Falta verlo en la consola |
| 3.7 | Rendimiento gráfico: lotes, SPU para vértices y texturas | `ps3-render` | 3.5, 2.3 | 30 imágenes por segundo en pelea 1 contra 1, como el original | en curso: subidas diferidas, pasos saltados y VIF hechos (56b4b59), sin medir en la consola; faltan pantalla dividida, prueba automática y prototipo en los SPU |
| 3.8 | Pelea a 1280x720 (hoy 512x448) y 60 imágenes por segundo estables, meta pedida por el usuario: imágenes intermedias como en PC y la preparación del dibujo en los SPU | `ps3-render` + `ps3-runtime` | 3.4, 6.1 | Medido en la consola: primero 30 estables, luego 720p, luego 60; la escena de referencia es la pantalla dividida (1P VS 2P), donde el usuario quiere también 60 | en curso: `scene_height=720` hecho y visto en RPCS3 frente al PC; faltan medirlo en la consola (`test_scene_ab=1`) y los 60 |

### Fase 4 — Sonido y vídeo

| Id | Tarea | Agente | Depende | Terminada cuando | Estado |
|---|---|---|---|---|---|
| 4.1 | Mezclador en `ps3audio.c`: 48 kHz, voces, volumen, panorama y tono | `ps3-sonido` | 1.1 | Un WAV generado coincide con el del PC | hecha |
| 4.2 | Efectos: decodificar ADPCM y atender la cola `SndCmd` | `ps3-sonido` | 4.1 | Suenan menús y golpes | hecha; falta escucharlos |
| 4.3 | Música y voces ADX: las 13 funciones `ADXT_*`, lectura en segundo plano | `ps3-sonido` | 4.1 | Seis reproductores a la vez sin cortes | hecha (187,5 bloques/s en RPCS3, 0 atrasos); seis a la vez solo en qemu |
| 4.4 | Vídeos de apertura y final con audio | `ps3-sonido` | 4.3 | Apertura completa y sincronizada | hecha (apertura: 2.811 imágenes, 0 omitidas en RPCS3); falta el mando físico |

### Fase 5 — Juego completo

| Id | Tarea | Agente | Depende | Terminada cuando | Estado |
|---|---|---|---|---|---|
| 5.1 | Recorrer los demás menús: Dragon History, torneos, tienda, evolución, opciones, repeticiones | `ps3-datos` | 1.7 | Cada pantalla abre, funciona y sale | en curso: abren todas las entradas del menú principal; falta entrar en cada submenú |
| 5.2 | Clasificar los 245 rellenos: implementar, dejar inofensivo o quitar | `ps3-runtime` | 1.7 | Ninguno se invoca en una sesión normal | hecha (0 rellenos) |
| 5.3 | Guardado y carga; compatibilidad con partidas de PS2/PC | `ps3-datos` | 5.1 | Guardar, reiniciar y cargar sin pérdida | en curso |
| 5.4 | Dos mandos, vibración y sticks | `ps3-runtime` | 1.7 | 1P vs 2P completo | hecha con mandos simulados; falta probar mandos reales |
| 5.5 | Peleas de resistencia: todos los personajes, escenarios y transformaciones | `ps3-pruebas` | 3.5, 4.3 | 161 personajes y todos los escenarios sin cierres | en curso: 81 combates cortos en PS3, 161 personajes y 35 escenarios, sin cierres ni fugas; falta la imagen de cada uno y las transformaciones en plena pelea |

### Fase 6 — PS3 real y publicación

| Id | Tarea | Agente | Depende | Terminada cuando | Estado |
|---|---|---|---|---|---|
| 6.1 | Primera prueba en consola (requiere una PS3 con CFW o HEN y que la ejecute el usuario) | principal | 1.7 | Carpeta de juego en USB cargada con webMAN (PKG de respaldo); menús y pelea; tiempos anotados | en curso: carpeta entregada el 2026-12-22, falta la prueba del usuario en su consola |
| 6.2 | Presupuesto de memoria: 256 MB principales y 256 MB de vídeo | `ps3-runtime` | 3.5 | Sin agotarse en el peor escenario | bloqueada |
| 6.3 | Instalador: extrae los datos del ISO del usuario y arma el paquete | `ps3-referencia` | 5.5 | De ISO a juego instalado siguiendo la guía | bloqueada |
| 6.4 | Guía, créditos y licencia; propuesta de cambios a Renzo | principal | 6.3 | Lo decide el usuario | bloqueada |

**Fuera de alcance de momento:** juego en línea, mods, lector de pantalla, texturas de reemplazo e imágenes intermedias.

## 4. Qué va en paralelo

- **Oleada 1:** 0.3, 1.1, 1.2, 1.3 + 1.4, 1.5, 1.6 + 2.2, 3.1 + 3.2. No comparten archivos.
- **Integración (1.7):** una sola mano, en RPCS3.
- **Oleada 2:** 0.4 + 1.8, 2.1, 3.3, 4.1 a 4.3.
- **Oleada 3:** 2.3 y 2.4, 3.4 a 3.6, 5.1 a 5.4.
- **Cierre:** 3.7, 4.4, 5.5 y fase 6.

Camino crítico: 1.2 → 1.7 → 1.8 → 2.3 → 3.7. El 3D puede adelantar 3.1 y 3.2, pero no se ve nada hasta 1.7.

## 5. Agentes

Definidos en `.claude/agents/`. El modelo y el esfuerzo dependen de lo que cuesta un error difícil de ver.

| Agente | Modelo | Esfuerzo | Por qué |
|---|---|---|---|
| `ps3-datos` | Opus | alto | Un campo mal convertido no falla donde está, sino mucho después |
| `ps3-runtime` | Opus | muy alto | Compilador, ABI y aritmética: afecta a todos los archivos |
| `ps3-render` | Opus | muy alto | La parte más grande y con menos referencias |
| `ps3-sonido` | Opus | medio | Formato conocido y con implementación de referencia en PC y Vita |
| `ps3-referencia` | Sonnet | alto | Mucho montaje de herramientas, con comprobación clara |
| `ps3-pruebas` | Sonnet | bajo | Ejecutar, mirar capturas y describir |
| `ps3-revisor` | Opus | alto | Última comprobación antes de integrar; no modifica nada |

## 6. Reglas de trabajo

1. Cada agente trabaja en su propia copia (worktree) y rama, y toca solo los archivos de su tarea.
2. Solo la sesión principal integra en `ps3/build-docker` y lanza RPCS3, salvo que encargue una prueba a `ps3-pruebas`.
3. Nada se da por hecho sin su prueba. Si no se pudo probar, se dice.
4. Los datos del disco no entran nunca en el repositorio, tampoco recortados ni como archivos de prueba.
5. Los cambios de PS3 no alteran el PC: van bajo `PORT_PS3`. El fork ya incumplía esto al empezar; lo arregla la tarea 0.5.
6. No se publica ni se sube nada sin que el usuario lo pida.

## 7. Riesgos

| Riesgo | Señal | Respuesta |
|---|---|---|
| Un formato sin documentar entero | `le_check` pasa, pero la pelea diverge | Comparar con el PC (0.4) y ampliar el convertidor |
| La lógica no baja de 16 ms en el PPU | Medición 2.1 | Float por hardware (2.3), AltiVec (2.4); después, simular a 30 Hz |
| Los efectos de memoria de la PS2 no caben en el RSX | 3.5 se atasca | Versión propia de cada efecto, como hizo el PC |
| RPCS3 oculta fallos de la consola | Va en RPCS3 y no en PS3 | Adelantar 6.1 en cuanto haya pelea |
| La memoria no alcanza | 6.2 | Texturas en memoria de vídeo y soltar copias |

## Tiempos en la consola

PS3 Slim con HEN, 2026-12-22, carpeta en USB con webMAN, versión de 4a12f63 (cálculos por software, efectos por RSX).
Tres peleas, sin cierres; 0 atrasos de sonido; 18,9 MB libres. Pelea en fase 3, media por paso del juego, contando los
que no se dibujan:

| Pelea | Pasos/s (de 30) | Sin dibujar | Total | Lógica | Dibujo (PPU) | RSX a 512x448 |
|---|---|---|---|---|---|---|
| 1 | 13,9 | 180 de 277 | 74,8 ms | 31,6 | 37,5 | 5,1 |
| 2 | 10,4 | 97 de 207 | 96,9 ms | 47,3 | 40,8 | 9,1 |

Menús: 55-60 pasos/s, pero hasta 4 de cada 5 sin dibujar (dibujo 12-16 ms). Vídeos: 23 ms por imagen. El límite es la
CPU, no el RSX.

La misma consola con 2.3 (cálculos en la FPU), 2026-12-23, dos peleas, también sin cierres:

| Pelea | Pasos/s (de 30) | Sin dibujar | Total | Lógica | Dibujo (PPU) | RSX |
|---|---|---|---|---|---|---|
| 1 | 22,5 | 326 de 450 | 50,8 ms | 14,6 | 34,7 | 4,8 |
| 2 | 25,8 | 312 de 413 | 44,2 ms | 10,7 | 32,6 | 3,5 |

La lógica baja a un tercio y la pelea avanza el doble de rápido, pero solo se dibujan unas 6 imágenes por segundo, casi
como antes (5): lo ganado se va en pasos que se saltan. Los menús gastan 15 ms de dibujo por paso aunque se salten 3 de
cada 5, así que parte del coste no depende de dibujar: cada paso vuelve a subir unos 2 MB de texturas, que se resumen
(`hash_bytes64`) y se reordenan texel a texel en la memoria del GS (`gs_core.c` `transfer_data`), aunque nadie la lea.

Aviso sobre las dos tablas: hasta 791d6d9 el registro contaba como lógica parte del dibujo cuando se alternan pasos
dibujados y saltados. La suma es correcta; el reparto, no. En 56b4b59 un paso saltado cuesta en RPCS3 2,4-2,9 ms (antes
6,2-6,6) y uno dibujado 12,9-14,2 (antes 14,8-16,0): 6-7 son órdenes del RSX y 4 VIF.

La misma consola con 56b4b59 (subidas diferidas, pasos saltados baratos), 2026-12-23, una pelea entera hasta el final,
sin cierres, imagen correcta según el usuario, 0 atrasos de sonido, 18,1 MB libres:

| Pelea | Pasos/s (de 30) | Sin dibujar | Total con espera | Lógica | Dibujo (PPU) | Espera | RSX |
|---|---|---|---|---|---|---|---|
| 1 | 29,8 | 360 de 597 | 33,3 ms | 7,3 | 22,7 | 3,3 | 16,4 por imagen dibujada |

La pelea ya va a la velocidad correcta; se dibujan unas 12 imágenes por segundo. Un paso dibujado cuesta 41-43 ms: RSX
(estado, vértices y órdenes) 20, VIF 10, GIF 4,5-5, programas VU 3,8, resumen 1,2, texturas 0,6-1,8, subidas 0,45. Uno
saltado, 8,2-8,8: VIF 4,8, GIF 2,3. Son unos 4500 dibujos, 43000 vértices y 800 KB de órdenes por imagen, contados en
RPCS3, donde el mismo paso cuesta un tercio. En los menús, 55 de 1120 imágenes pasan de 36 ms al mover el cursor.

Para 30 imágenes por segundo, lógica y dibujo han de caber en 33 ms: geometría retenida en memoria de vídeo, y el
recorrido de la lista en un segundo hilo, como la PS2 lo hacía en su VIF.

Las dos cosas están hechas en c9397e9; la versión entregada para la prueba 4 es 8978959 (añade `fps60`, apagado), sin medir
en la consola. En RPCS3,
misma pelea: un paso dibujado baja de 9,8 a 4,6 ms, con 1079 dibujos y 267 KB de órdenes por imagen; 0 bloques cambiados
sin carga y 0 atrasos de sonido. Con `test_scene_ab=1` la pelea alterna 448 y 720 líneas sin fallos a la vista.

Prueba 4 en la consola (8978959), 2026-12-23: **30 imágenes por segundo estables, entera y dividida**, ninguna saltada en
fase 3, 0 bloques cambiados sin carga, 0 atrasos de sonido, 14,7 MB libres, imagen correcta según el usuario:

| Pelea (448) | Imágenes/s | Lógica | Dibujo (PPU, en su hilo) | RSX |
|---|---|---|---|---|
| Entera | 30 | 8,5-9,2 ms | 17,1-17,6 ms | 23,3-23,6 ms |
| Dividida | 30 | 8,0-9,0 ms | 15,8-17,9 ms | 19,7-19,8 ms |

El RSX de la prueba 3 no eran 6,5 ms: el registro dividía entre todas las imágenes, también las saltadas. Por imagen
dibujada eran 15-18. Con `fps60=1` se apagaba solo cada 4 s (unas 17 intermedias en 600 pasos): dos imágenes no caben en
33 ms. El freno para 60 fps y para 720p es ahora el RSX. La escena a 720p quedó sin medir (faltaba `test_scene_ab`).

Pedido por el usuario (2026-12-23): suavizar los dientes de sierra, que en su televisor se notan mucho. Por orden, cuando
se sepa qué tiempo del RSX queda libre: escena a 720 (hecha), un suavizado en la ampliación (`out_begin`), y MSAA solo si
el contorno, que lee la profundidad y los números de objeto, lo admite.

Entregada para la prueba 5: a193196, con `test_rsx_ab=1` (una pelea de 3 minutos), y aparte `scene_height=720` y `fps60=1`.

Prueba 5 (2026-12-23, solo la rotación): 30 estables, 0 saltadas en fase 3; el chip baja de 20,0 a 11,2 ms con todas las opciones
(`render3d.md` 9), justo lo que pedía `fps60`. Se vieron desgarros y un recuadro sin el muro del escenario. Para la 6: `rsx_tile`
fijo desde el arranque, sin zcull ni profundidad comprimida, y `smooth_edges`. Pedido por el usuario: un panel dentro del juego
(L3+R3, `render3d.md` 9) para no cambiar `bt3_settings.txt` en cada prueba.
Se añaden la escena a 576 líneas y el tamaño automático (448, 576 o 720 según lo que tarde el chip), y los dibujos por sección en el
registro. En RPCS3 sube y baja solo, también con `fps60`; en la consola, sin medir.
