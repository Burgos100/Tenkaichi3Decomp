# Renderer 3D en el RSX (tareas 3.3 y 3.4)

La pelea entera y los menús se dibujan en el RSX (`port/ps3/gs_rsx3d.c`). **[medido]**: visto en RPCS3. **[consola]**: RPCS3
no puede decirlo. La referencia de imagen es el rasterizador por software, salvo en `TEST.DATE` y `FBA`, que no tiene: allí la barra de ki sale siempre llena y el cielo, más claro.

Comparar: `test_rsx3d_pair=N` dibuja una lista de cada N dos veces, por software y en el RSX, y guarda las dos capturas (la
segunda parte de la imagen que dejó la primera, sin el borrado que va antes de la lista). `rsx3d=0` vuelve al software.
El PC dibuja la misma demostración (`test_demo=1`) en el contenedor de `referencia/`: `BT3_DEMO=1 BT3_GS=1
BT3_GS_FROM=<fotograma> BT3_SHOT=<cada cuántos>`.

## 1. Dónde se engancha

- Con `sGpu` a 1, `gs_core.c` envía cada primitiva a `GsGpu_Draw` y `gs_vu1.c` cambia los programas de VU1 por
  `GsGpu_DrawVu0/4/6`. `gs_draw.c` no se compila en PS3: se portó su lógica de estado, no el archivo.
- Pelea y menús van por aquí; al software solo los fotogramas con una imagen subida directa a la pantalla (vídeo de
  fondo) y los 8 siguientes. Se decide al acabar cada fotograma (`Gs_Rsx3dNext`): su borrado llega antes que su lista.
- Los menús difieren del software en 4 a 7 niveles de media: este promedia dos filas de textura; el RSX filtra como el GS.
- Se dibuja en el orden de llegada, sin guardar la lista. Lo no soportado se omite y se cuenta (`skipped pass / work / room / later`).

## 2. Destinos

| Destino | Formato | Tamaño | Uso |
|---|---|---|---|
| Imagen | A8R8G8B8 + Z24S8 | 512×448 en 512×512, o 1280×720 (abajo) | 1 MB + 1 MB, o 3,5 + 3,5; sustituye al destino del 2D y su Z16 |
| Página 0x150 | A8R8G8B8 | 256×256 | Sombra de luchadores (programa 6) y primer paso del brillo |
| 0x170, 0x1F6, 0x1F8 | A8R8G8B8 | 128², 64², 64² | Cadena del brillo |
| Dos copias de la imagen | A8R8G8B8 | El de la imagen | Número de objeto de cada píxel (su alfa); fotograma del que parte un fundido |
| Búfer de pantalla | A8R8G8B8 + Z24S8 propio | 1280×720 | La imagen ampliada y, encima, el HUD a su tamaño (abajo) |

- **Tamaño de la imagen: `scene_height`.** 448 (por defecto) es el del GS, comparable con el software. Más (hasta 720) la dibuja con
  esas líneas y la forma de la pantalla (1280×720 en 16:9, 960×720 en 4:3). Solo cambian el visor y el recorte: nada se desplaza
  7/16 de píxel (`large`) y el 2D se queda dentro de su recorte, como en el HUD. Las páginas de trabajo siguen al tamaño de la PS2 y
  leen una imagen reducida a 512×448 (`AT_SMALL`), media de los píxeles: la regla del PC (`GLOW_NATIVE`), sin la cual el brillo
  parpadea. El contorno mide un píxel de PS2. Cuesta 14 MB de vídeo y cuatro veces los píxeles. **[consola]** el tiempo.
- `test_scene_ab=1` con `test_console_log=1` alterna 448 y 720 en cada tramo del registro (20 s como máximo), que dice el tamaño. El
  cambio espera al final de un fundido, cuya imagen de partida se perdería.
- **HUD nítido.** Con la marca 0x70 (`BtlGame_Draw`) la imagen se amplía ya al búfer de pantalla y lo que falta del
  fotograma (HUD, pausa, textos, fundidos) se dibuja allí: los mismos dibujos, con otro destino. Vale porque nada de eso lee la
  imagen ni la profundidad: solo el color y el alfa que escribe él mismo, y la máscara de las barras va en la plantilla propia.
  Las coordenadas de cada pieza se quedan dentro de su recorte de la hoja (`keep_inside`), como `packed2d` en el PC. El
  fundido copia entonces el búfer de pantalla, no la imagen. `hud_720p=0` lo dibuja en la imagen, como antes;
  `test_rsx3d_pair` también, para poder comparar. Las capturas de una pelea salen a 1280×720.
- Cada destino guarda `cleared`, `stale` y la generación de su página, como `gsTargets` en `gs_draw.c`: así se sabe si una
  textura que apunta a esa dirección es el destino o datos subidos después. Cambiar de destino vacía la caché de texturas.

## 3. Profundidad

- El GS guarda enteros y "más cerca" es mayor: prueba `GEQUAL`/`GREATER`, borrado a 0. Z24S8 guarda también enteros de 24
  bits, así que **no hace falta escribir profundidad en el programa de fragmentos**, que apagaría el descarte temprano.
- Ventana: `scale.z = 1`, `offset.z = 0` (los shaders dan z en 0..w). `rsxSetZMinMaxControl(0, 1, 0)`: no recorta por cerca ni lejos.
- **Sesgo.** Si el RSX trunca al guardar, `bias = 0` da el entero del GS; si redondea, `bias = -0,5`. Es la constante
  `offset.z`. Al arrancar se dibuja un cuadro a z = n + 0,75, se lee el búfer y se elige; sale en el registro como
  `rsx3d: depth …`. **[consola]**: RPCS3 guarda la profundidad en coma flotante y no la escribe en memoria (lee 0).
- **Precisión.** Error medido con `port/tests/ps3shaders/check.py`: hasta 2,9 pasos de 2^24 (hasta 2 vienen de la matriz en 32 bits).
  Las capas de un luchador empatan porque comparten programa y constantes de posición: no separarlas en dos programas. Las
  primitivas del GS llevan 2 pasos de ventaja, como en el PC (`Z_LEAD`): **[medido]** con 2 no parpadea nada.

## 4. Vértices

- Los tres programas comparten disposición: posición en ATTR0, normal o color en ATTR2, ST en ATTR8. Programas 0 y 4: 48
  bytes (0, 16, 32). Programa 6: 64 bytes, color en 32. `vu.mem` ya está en palabras nativas: `memcpy` directo al anillo.
- **Tiras directas**, sin índices: el GS no descarta caras. Con marcas de "no dibujar" (programas 6 y 7) la tira se parte en trozos.
- Anillo en memoria de vídeo, dos mitades (una por fotograma) de 65 536 vértices, para lo que se hace nuevo en cada imagen.

### Modelos que se quedan (`gs_vu1.c`, `GsVu1_Mesh`)

La geometría de un modelo es un bloque de su archivo que la lista llama (CALL); los huesos van en constantes. El bloque se
recorre una vez: sus vértices se quedan en memoria de vídeo (24 MB), las tiras seguidas con la misma textura se unen con
triángulos sin superficie y de las cabeceras se guardan los registros. Van así el escenario (programa 399) y los luchadores
(127, 124, 99 y 101). La sombra del suelo (451) cambia en cada imagen; 94 y 104 siguen por el camino de siempre.

**Cuándo deja de valer.** Nada en el juego escribe en un modelo, pero su memoria se reutiliza. Un bloque se suma entero si
la lista anterior no lo tenía o si se cargó un archivo desde entonces (`gLeLoads`); los demás, por turnos, todos en 16 listas.
Uno que cambie en su turno (escrito en uso) deja de ser modelo, y el registro lo cuenta («cambiados sin carga»: debe ser 0).
`meshes=0` los quita y envía cada tira en cada imagen, como antes. **[medido]** 81 peleas con todos los personajes y
escenarios: 9,8 GB de bloques, 5 % sumado, 48 memorias reutilizadas, ningún cambio sin ver.

**[medido, RPCS3]** por imagen, fase 3 de una pelea, antes y ahora: 5 200 y 1 230 dibujos; 46 000 y 3 600 vértices de VU como
máximo; 816 y 280 KB de órdenes. A pantalla dividida: 7 450 y 2 210 dibujos, 1 489 y 475 KB.

**Estado recordado** (`state_get`): los registros del GS se convierten en estado del RSX una vez; valen los 128 últimos
mientras no se suba nada (`gGsUploads`), ni se dibuje en otra página, ni empiecen el HUD u otro fotograma (`sStateGen`).
**Subidas aplazadas** (`gs_core.c`, `sBlkNew`): una subida solo se anota; los bytes se colocan cuando algo los lee o al acabar
la lista, si no son los que ya estaban.

## 5. Shaders (hechos en 3.2)

`port/ps3/shaders/scene_shaders.h`. Medidos en el binario que produce `cgcomp`: instrucciones / registros
(límite de vértices: 512 / 48, y 468 constantes, de las que usan 32): `vu0` 51 / 4, `vu4` 15 / 2, `vu6` 20 / 2, `gs` 7 / 0.
De fragmentos: `gs` 10 / 3 con una lectura de textura, `table` 5 / 2 con dos, `edge` 34 / 5 con diez.

- Constantes 0..23 = primeros 24 cuádruples de la memoria de VU1, tal cual: una llamada a
  `rsxLoadVertexProgramParameterBlock` por tira, solo si cambian. 24..30 = estado del dibujo (`scene.cgh`).
- **Ninguna constante de fragmentos**: en el RSX viven dentro del código. La función de textura (TFX/TCC) llega por
  interpoladores. Tampoco `{literales}`: `cgcomp -a` los quita sin avisar (el contorno salía al revés); `check.py` lo ve.
- El color va en TEXCOORD1 con 1,0 = 0x80, porque COLOR satura en 1,0 (mismo motivo que en `menu2d`).
- Diferencia conocida: el GS interpola el color en pantalla; el RSX y el PC, con perspectiva (triángulos grandes y cercanos).

## 6. Texturas

Siempre sueltas, no en atlas: escenarios y luchadores usan repetición (`CLAMP`) y filtrado. 64 MB y 1024 ranuras. **[medido]** 668
texturas distintas en una pelea de 1 200 fotogramas, 0 expulsiones. Ninguna se sobrescribe hasta que el RSX acaba el fotograma que la usa.

## 7. Estado del GS en el RSX

| GS | RSX |
|---|---|
| `ALPHA` (A−B)·C+D | Tabla de `blend_key`: factores {0, 1, C, 1−C} y ecuación ADD / SUBTRACT / REVERSE_SUBTRACT; alfa ONE, ZERO |
| C = As, Ad, FIX | SRC_ALPHA, DST_ALPHA, CONSTANT_ALPHA (`rsxSetBlendColor`) |
| As > 0x80 | `stsel.w = 1`: el shader multiplica por el alfa y el factor de origen es ONE |
| `TEST.ATE` | `rsxSetAlphaFunc` con referencia (AREF − 0,5)·255/128. Solo AFAIL = KEEP, como el PC. **[medido]** |
| `FRAME.FBMSK` | `rsxSetColorMask` por canal completo. Máscaras parciales: contar y omitir |
| `TEST.DATE`, `FBA` | **Bit 0 de la plantilla** = bit 7 del alfa, como en Vita. **[medido]** |

Plantilla y no un segundo destino de color como el PC, que doblaría la escritura de cada píxel. Resuelve también la sombra plana: DATE +
FBA con `EQUAL 0` y `REPLACE 1` oscurece cada píxel una vez. Límite: el bit es por dibujo cuando el alfa varía dentro del triángulo.

## 8. Pases con versión propia

El PC descarta los que dependen de la memoria de la PS2 (`draw_state`) y los sustituye.

| Pase | En el RSX |
|---|---|
| Tablas por profundidad (niebla, brillo, desenfoque) | `table.fp`: Z24S8 leído como A8R8G8B8 indexa 256×1. **[consola]** |
| Tablas por número de objeto (tinte, máscara del brillo) | `table.fp` sobre la copia de la imagen |
| Contorno | `edge.fp`: compara el número con los cuatro vecinos y resta 0x64 a la imagen |
| Brillo y desenfoque | Cadena 0x150 → 0x170 → 0x1F6 ↔ 0x1F8 con sprites normales; bordes con `CLAMP_TO_EDGE` |
| Sombra en el suelo | Silueta en 0x150, leída como textura por `vu6` con DATE + FBA |
| Luchador pegado a la cámara (`GfxAlphaKey`) | Solo escribe su número, 0xF4 a 0xFE, y el tinte lo colorea. Por encima de 0x80 no cabe: se escribe un byte impar, que ningún otro número usa, y `table_get` lo deshace |
| Fundido entre planos | `GsGpu_Snapshot` copia la imagen; el juego recibe negro y su sprite dibuja la copia |

Son del juego, no fallos: el filo recto de explosiones y polvo contra el suelo (el PC lo dibuja igual en el mismo
fotograma) y los triángulos verdes a un lado, que son el muro del borde del escenario (`EftBound_*`, `eft_g.c`).
No se portan: paquetes de texturas, luz de borde de los mods, muestreo por bloques, interpolación a más de 60.

## 9. Medir

`test_console_log=1` escribe por tramo de pelea las partes del dibujo y «por paso dibujado»: dibujos, vértices, órdenes,
estados y modelos. `test_demo=1,test_bench=N`: dos peleas de N pasos, iguales en todas las compilaciones, entera y dividida.
`test_skip=N` salta pasos a propósito. Instrucciones por función de una lista: `port/tests/ps3spu/draw.sh`.
Por hacer: `gcmSetTileInfo` y `gcmBindZcull` para la imagen, registros de media precisión.

## 10. Memoria de vídeo (256 MB)

Pantalla 2 × 3,5 MB (720p) y su plantilla 8 MB (cabe 1080p), imagen y profundidad 2 MB, copias y páginas de trabajo 2,4 MB, vértices
38 MB (24 de los modelos), texturas 64 MB, 2D 69 MB: unos 191 de los 249 que da el sistema. Con `scene_height=720` quedan 44 MB.

## 11. Riesgos

- La primera vez que corre un EBOOT nuevo, RPCS3 omite dibujos mientras compila sus shaders: comparar desde la segunda.
- Cielo blanco intermitente: no ha vuelto en 5 ejecuciones desde que la plantilla se borra en cada fotograma.
- El orden de bytes al leer Z24S8 como color y el comportamiento de la plantilla pueden diferir entre RPCS3 y la consola.
- `cgcomp` quita la corrección de perspectiva a un `MUL` que lee un interpolador (sale dividido por w): `check.py` lo busca.
- librsx escribe en la posición vieja al acabarse un fragmento de 32 KB de órdenes: `ps3video.c` usa el búfer en una pieza.
