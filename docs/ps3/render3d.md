# Renderer 3D en el RSX (tareas 3.3 y 3.4)

**Hechos los pasos 1 a 7 de la sección 9** (`port/ps3/gs_rsx3d.c`): la pelea entera y los menús se dibujan en el RSX. **[medido]**: visto en RPCS3. **[consola]**: RPCS3 no puede decirlo. La referencia de imagen es el rasterizador por
software, salvo en `TEST.DATE` y `FBA`, que no tiene: allí la barra de ki sale siempre llena y el cielo, más claro.

Comparar: `test_rsx3d_pair=N` dibuja una lista de cada N dos veces, por software y en el RSX, y guarda las dos capturas.
Volver al software: `rsx3d=0`. **[medido]** una lista de pelea: 14 a 18,6 ms de PPU, 16,4 de media, con el PC libre
(el doble si otro programa lo carga). Por software, de 2,5 a 4,4 s. El PC dibuja la misma pelea de demostración (`test_demo=1`) en el
contenedor de `referencia/`: `BT3_DEMO=1 BT3_GS=1 BT3_GS_FROM=<fotograma> BT3_SHOT=<cada cuántos>`.

## 1. Dónde se engancha

- Con `sGpu` a 1, `gs_core.c` envía cada primitiva a `GsGpu_Draw` y `gs_vu1.c` cambia los programas de VU1 por
  `GsGpu_DrawVu0/4/6`. `gs_draw.c` no se compila en PS3: se portó su lógica de estado, no el archivo.
- Pelea y menús van por aquí; al software solo los fotogramas con una imagen subida directa a la pantalla (vídeo de
  fondo) y los 8 siguientes. Se decide al acabar cada fotograma (`Gs_Rsx3dNext`): su borrado llega antes que su lista.
- Los menús difieren del software en 4 a 7 niveles de media: este promedia dos filas de textura; el RSX filtra como el GS.
- Se dibuja en el orden de llegada, sin guardar la lista: el RSX va un fotograma por detrás y el PPU no espera.
- Una primitiva no soportada se omite y se cuenta por motivo en el registro (`skipped pass / work / room / later`).

## 2. Destinos

| Destino | Formato | Tamaño | Uso |
|---|---|---|---|
| Imagen | A8R8G8B8 + Z24S8 | 512×448 en 512×512, o 1280×720 (abajo) | 1 MB + 1 MB, o 3,5 + 3,5; sustituye al destino del 2D y su Z16 |
| Página 0x150 | A8R8G8B8 | 256×256 | Sombra de luchadores (programa 6) y primer paso del brillo |
| 0x170, 0x1F6, 0x1F8 | A8R8G8B8 | 128², 64², 64² | Cadena del brillo |
| Dos copias de la imagen | A8R8G8B8 | El de la imagen | Número de objeto de cada píxel (su alfa); fotograma del que parte un fundido |
| Búfer de pantalla | A8R8G8B8 + Z24S8 propio | 1280×720 | La imagen ampliada y, encima, el HUD a su tamaño (abajo) |

- **Tamaño de la imagen: `scene_height`.** 448 (por defecto) es el del GS, píxel a píxel, comparable con el software. Más
  (hasta 720) la dibuja con esas líneas y la forma de la pantalla: 1280×720 en 16:9, 960×720 en 4:3. Solo cambian el visor y el
  recorte; las coordenadas siguen siendo las del GS. Entonces:
  - nada se desplaza 7/16 de píxel (`large`), y el 2D se queda dentro de su recorte, como en el HUD;
  - las páginas de trabajo siguen al tamaño de la PS2 y no leen la imagen grande, sino una reducida a 512×448 (`AT_SMALL`) en la que
    cada píxel es la media de los que cubre: es la regla del PC (`GLOW_NATIVE`), sin la cual el brillo parpadea;
  - el contorno mide un píxel de PS2 (1,9 × 1,6), estrechado en 16:9 como en el PC;
  - cuesta 14 MB de vídeo y cuatro veces los píxeles. **[consola]** el tiempo.
- `test_scene_ab=1` con `test_console_log=1` alterna 448 y 720 en cada tramo del registro, que dice el tamaño de cada uno. El cambio
  espera al final de un fundido, cuya imagen de partida se perdería.
- **HUD nítido.** Con la marca 0x70 (`BtlGame_Draw`) la imagen se amplía ya al búfer de pantalla y lo que falta del
  fotograma (HUD, pausa, textos, fundidos) se dibuja allí: los mismos dibujos, con otro destino. Vale porque nada de eso lee la
  imagen ni la profundidad: solo el color y el alfa que escribe él mismo, y la máscara de las barras va en la plantilla propia.
  Las coordenadas de cada pieza se quedan dentro de su recorte de la hoja (`keep_inside`), como `packed2d` en el PC. El
  fundido copia entonces el búfer de pantalla, no la imagen. `hud_720p=0` lo dibuja en la imagen, como antes;
  `test_rsx3d_pair` también, para poder comparar. Las capturas de una pelea salen a 1280×720.
- Cada destino guarda `cleared`, `stale` y la generación de su página, como `gsTargets` en `gs_draw.c`: así se sabe si una
  textura que apunta a esa dirección es el destino o datos subidos después.
- Cambiar de destino cuesta: `rsxSetSurface` más `rsxInvalidateTextureCache` antes de leer lo recién dibujado.

## 3. Profundidad

- El GS guarda enteros y "más cerca" es mayor: prueba `GEQUAL`/`GREATER`, borrado a 0. Z24S8 guarda también enteros de 24
  bits, así que **no hace falta escribir profundidad en el programa de fragmentos**, que apagaría el descarte temprano.
- Ventana: `scale.z = 1`, `offset.z = 0` (los shaders dan z en 0..w). El 2D usa 0,5/0,5: hay que cambiarlo al unificar.
- `rsxSetZMinMaxControl(0, 1, 0)`: el GS no recorta por plano cercano ni lejano. **[medido]** no recorta.
- **Sesgo.** Si el RSX trunca al guardar, `bias = 0` da el entero del GS; si redondea, `bias = -0,5`. Es la constante
  `offset.z`. Al arrancar se dibuja un cuadro a z = n + 0,75, se lee el búfer y se elige; sale en el registro como
  `rsx3d: depth …`. **[consola]**: RPCS3 guarda la profundidad en coma flotante y no la escribe en memoria (lee 0).
- **Precisión.** Los programas calculan en 32 bits. Error medido con `port/tests/ps3shaders/check.py`: hasta 2,9 pasos de
  2^24 (hasta 2 vienen de la propia matriz en 32 bits; por debajo de 2^22, cerca de 1). Consecuencias:
  - las capas de un luchador empatan porque comparten programa y constantes de posición: no separarlas en dos programas;
  - las primitivas del GS llevan 2 pasos de ventaja en el PC (`GS_Z_LEAD`). Puede no bastar lejos de la cámara: que sea
    constante y empezar en 2. **[medido]** con 2 no parpadea nada en la pelea probada.
- `ZBUF.PSM` decide el máximo (`scale.z`): 24 bits en la imagen. Si aparece otro, se registra.

## 4. Vértices

- Los tres programas comparten disposición: posición en ATTR0, normal o color en ATTR2, ST en ATTR8. Programas 0 y 4: 48
  bytes (0, 16, 32). Programa 6: 64 bytes, color en 32. `vu.mem` ya está en palabras nativas: `memcpy` directo al anillo.
- **Tiras directas** (`GCM_TYPE_TRIANGLE_STRIP`), sin índices ni listas de triángulos como en el PC: el GS no descarta
  caras, así que el sentido no importa. Con marcas de "no dibujar" (programas 6 y 7) la tira se parte en trozos.
- Capa 4 (programa 7): el cuarto componente es una marca, no un peso; al copiar se escribe 1,0.
- Anillo en memoria de vídeo, dos mitades (una por fotograma), reiniciado tras `Port_Ps3VideoWaitFlip`. Son 2 × 3 MB (65 536
  vértices por fotograma). **[medido]** máximo 46 781 vértices y 782 KB de órdenes (tope: 1 000 KB). Las dos capas de un
  luchador comparten vértices y constantes: copiarlos y compararlos era un tercio del tiempo de la lista.
- El 2D usa su anillo de 16 384 vértices; las primitivas del GS en pelea van a otro de 32 768 con `gs.vp`.

## 5. Shaders (hechos en 3.2)

`port/ps3/shaders/scene_shaders.h`. Medidos en el binario que produce `cgcomp`:

| Programa | Instrucciones | Registros | Constantes | Entradas |
|---|---|---|---|---|
| Límite del RSX (vértices) | 512 | 48 | 468 | 16 |
| `vu0` (capas 0 a 5) | 51 | 4 | 32 | 3 |
| `vu4` | 15 | 2 | 32 | 3 |
| `vu6` | 20 | 2 | 32 | 2 |
| `gs` (vértices) | 7 | 0 | 32 | 3 |
| `gs` (fragmentos) | 10, una lectura de textura | 3 | 0 | 3 interpoladores |
| `table` (fragmentos) | 5, dos lecturas | 2 | 0 | 2 interpoladores |
| `edge` (fragmentos) | 34, diez lecturas | 5 | 0 | 3 interpoladores |

- Constantes 0..23 = primeros 24 cuádruples de la memoria de VU1, tal cual: una llamada a
  `rsxLoadVertexProgramParameterBlock` por tira, solo si cambian. 24..30 = estado del dibujo (`scene.cgh`).
- **Ninguna constante de fragmentos**: en el RSX viven dentro del código. La función de textura (TFX/TCC) llega por
  interpoladores. Tampoco `{literales}`: `cgcomp -a` los quita sin avisar (el contorno salía al revés); `check.py` lo ve.
- El color va en TEXCOORD1 con 1,0 = 0x80, porque COLOR satura en 1,0 (mismo motivo que en `menu2d`).
- Diferencia conocida: el GS interpola el color en pantalla y el RSX con perspectiva. Se ve en triángulos grandes y
  cercanos. El PC hace lo mismo que el RSX; solo se corrige si una captura lo pide.

## 6. Texturas

- Se reutiliza de `gs_rsx2d.c`: expansión de texel, clave por contenido y paleta, y texturas sueltas. Hay que sacar esas
  funciones de `static` a una cabecera común; no copiarlas.
- **En 3D, siempre textura suelta, no atlas**: escenarios y luchadores usan repetición (`CLAMP`) y filtrado.
- Presupuesto: 64 MB actuales y 256 ranuras. El PC admite muchas más; Vita usa 384. Son 1024 ranuras. **[medido]** 668
  texturas distintas en una pelea de 1 200 fotogramas, 0 expulsiones.
- Alfa: hoy `expand_texel` lleva 0x80 a 0xFF y satura lo mayor. Con texturas de GS, el shader espera el alfa **sin
  tocar** (`k = 255/128`); si se reutiliza la expansión actual, `k = 1` y se pierde lo que pase de 0x80. Decidir una vez.
- Una textura no se sobrescribe hasta que el RSX termina el fotograma que la usa (regla ya vigente en el 2D).

## 7. Estado del GS en el RSX

| GS | RSX |
|---|---|
| `ALPHA` (A−B)·C+D | Tabla de `blend_key`: factores {0, 1, C, 1−C} y ecuación ADD / SUBTRACT / REVERSE_SUBTRACT; alfa ONE, ZERO |
| C = As, Ad, FIX | SRC_ALPHA, DST_ALPHA, CONSTANT_ALPHA (`rsxSetBlendColor`) |
| As > 0x80 | `stsel.w = 1`: el shader multiplica por el alfa y el factor de origen es ONE |
| `TEST.ATE` | `rsxSetAlphaFunc` con referencia (AREF − 0,5)·255/128. Solo AFAIL = KEEP, como el PC. **[medido]** |
| `TEST.ZTST`, `ZBUF.ZMSK` | `rsxSetDepthFunc`, `rsxSetDepthWriteEnable` |
| `FRAME.FBMSK` | `rsxSetColorMask` por canal completo. Máscaras parciales: contar y omitir |
| `TEST.DATE`, `FBA` | **Bit 0 de la plantilla** = bit 7 del alfa, como en Vita. **[medido]** |
| `SCISSOR` | `rsxSetScissor` |

- **Por qué plantilla y no un segundo destino de color como el PC:** el bit 7 no cabe en un alfa donde 0x80 ya es 1,0. Un
  segundo destino (MRT) doblaría la escritura de cada píxel; la plantilla ya viene en Z24S8.
- Además resuelve la sombra plana: DATE + FBA con `EQUAL 0` y `REPLACE 1` oscurece cada píxel una sola vez.
  Límite: el bit es por dibujo, no por píxel, cuando el alfa varía dentro del triángulo. Vita vive con ello.

## 8. Pases con versión propia

El PC descarta los que dependen de la memoria de la PS2 (`draw_state`) y los sustituye. En el RSX:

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

## 9. Orden de construcción

1 a 4. Escenario, luchadores, primitivas del GS con profundidad y HUD (3.3).
5 a 7. Mezclas y máscaras, sombra en el suelo, contorno, tablas, brillo y fundidos (3.4).
8. **Rendimiento**: `gcmSetTileInfo` y `gcmBindZcull` para la imagen, `rsxClearSurface` en vez del sprite de borrado,
   geometría fija del escenario en memoria de vídeo por contenido (lo hizo Vita), registros de media precisión. (3.7)

## 10. Memoria de vídeo (256 MB)

Pantalla 2 × 3,5 MB (720p) y su plantilla 8 MB (cabe 1080p), imagen y profundidad 2 MB, copias y páginas de trabajo 2,4 MB, vértices
38 MB (24 de ellos, las mallas que se quedan), texturas 64 MB, y las del 2D por software, 69 MB: unos 191 de los 249 que da el sistema.
Quedan 58 MB; con `scene_height=720`, 44 MB.

## 11. Riesgos

- La primera vez que corre un EBOOT nuevo, RPCS3 omite dibujos mientras compila sus shaders: comparar desde la segunda.
- Cielo blanco intermitente: no ha vuelto en 5 ejecuciones desde que la plantilla se borra en cada fotograma.
- El orden de bytes al leer Z24S8 como color y el comportamiento de la plantilla pueden diferir entre RPCS3 y la consola.
- `cgcomp` quita la corrección de perspectiva a un `MUL` que lee un interpolador (sale dividido por w): `check.py` lo busca.
- librsx escribe en la posición vieja al acabarse un fragmento de 32 KB de órdenes: `ps3video.c` usa el búfer en una pieza.
