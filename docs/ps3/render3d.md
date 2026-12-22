# Renderer 3D en el RSX: diseño (tarea 3.3)

Solo diseño: nada de esto está implementado ni visto en pantalla. **[medir]** marca lo que hay que confirmar en RPCS3
o en consola antes de darlo por bueno. La referencia de imagen es el rasterizador por software.

## 1. Dónde se engancha

- El núcleo ya separa los dos caminos: con `sGpu` a 1, `gs_core.c` envía cada primitiva a `GsGpu_Draw` y `gs_vu1.c`
  cambia los programas de VU1 por `GsGpu_DrawVu0/4/6`. En PS3 `sGpu` es 0 y esas funciones están vacías (`ps3compat.c`).
- Archivo nuevo `port/ps3/gs_rsx3d.c` con las `GsGpu_*` de verdad. `gs_draw.c` no se compila en PS3 (arrastra SDL,
  interpolación, paquetes de texturas): se porta su lógica de estado (`draw_state`, `blend_key`), no el archivo.
- Con `sGpu` a 1 la tabla 2D (`gGs2d`) deja de recibir primitivas, así que el 3D debe aceptar también HUD y menús. Hasta
  entonces: menús por el camino 2D actual y 3D solo en pelea, elegido al empezar el fotograma. Ajuste `rsx3d=0` para
  volver al software y comparar.
- Se dibuja en el orden de llegada, sin guardar la lista: el RSX va un fotograma por detrás y el PPU no espera.
- Una primitiva no soportada se omite y se cuenta por motivo en el registro. La regla del 2D (todo o nada) no sirve aquí:
  un solo efecto pendiente dejaría la pelea sin imagen.

## 2. Destinos

| Destino | Formato | Tamaño | Uso |
|---|---|---|---|
| Imagen | A8R8G8B8 + Z24S8 | 512×448 en 512×512 | 1 MB + 1 MB; sustituye al destino del 2D y su Z16 |
| Página 0x150 | A8R8G8B8 | 256×256 | Sombra de luchadores (programa 6) y primer paso del brillo |
| 0x170, 0x1F6, 0x1F8 | A8R8G8B8 | 128², 64², 64² | Cadena del brillo |
| 0x1FF (marca del port) | A8R8G8B8 | 512×448 | Copia de la imagen para el fundido entre planos |

- Resolución de PS2 primero: es comparable píxel a píxel con el software. Subirla es la tarea 3.7.
- Cada destino guarda `cleared`, `stale` y la generación de su página, como `gsTargets` en `gs_draw.c`: así se sabe si una
  textura que apunta a esa dirección es el destino o datos subidos después.
- Cambiar de destino cuesta: `rsxSetSurface` más `rsxInvalidateTextureCache` antes de leer lo recién dibujado.
- La presentación (`present()` en `gs_rsx2d.c`) no cambia.

## 3. Profundidad

- El GS guarda enteros y "más cerca" es mayor: prueba `GEQUAL`/`GREATER`, borrado a 0. Z24S8 guarda también enteros de 24
  bits, así que **no hace falta escribir profundidad en el programa de fragmentos**, que apagaría el descarte temprano.
- Ventana: `scale.z = 1`, `offset.z = 0` (los shaders dan z en 0..w). El 2D usa 0,5/0,5: hay que cambiarlo al unificar.
- `rsxSetZMinMaxControl(0, 1, 0)`: el GS no recorta por plano cercano ni lejano. **[medir]**
- **Sesgo.** Si el RSX trunca al guardar, `bias = 0` da el entero del GS; si redondea, `bias = -0,5`. Es la constante
  `offset.z`. Prueba: dibujar un cuadro a z = n + 0,75 y leer el búfer. **[medir]**
- **Precisión.** Los programas calculan en 32 bits. Error medido con `port/tests/ps3shaders/check.py`: hasta 2,9 pasos de
  2^24 (hasta 2 vienen de la propia matriz en 32 bits; por debajo de 2^22, cerca de 1). Consecuencias:
  - las capas de un luchador empatan porque comparten programa y constantes de posición: no separarlas en dos programas;
  - las primitivas del GS llevan 2 pasos de ventaja en el PC (`GS_Z_LEAD`). Puede no bastar lejos de la cámara: que sea
    constante y empezar en 2. **[medir]**
- `ZBUF.PSM` decide el máximo (`scale.z`): 24 bits en la imagen. Si aparece otro, se registra.

## 4. Vértices

- Los tres programas comparten disposición: posición en ATTR0, normal o color en ATTR2, ST en ATTR8. Programas 0 y 4: 48
  bytes (0, 16, 32). Programa 6: 64 bytes, color en 32. `vu.mem` ya está en palabras nativas: `memcpy` directo al anillo.
- **Tiras directas** (`GCM_TYPE_TRIANGLE_STRIP`), sin índices ni listas de triángulos como en el PC: el GS no descarta
  caras, así que el sentido no importa. Con marcas de "no dibujar" (programas 6 y 7) la tira se parte en trozos.
- Capa 4 (programa 7): el cuarto componente es una marca, no un peso; al copiar se escribe 1,0.
- Anillo en memoria de vídeo, dos mitades (una por fotograma), reiniciado tras `Port_Ps3VideoWaitFlip`. Empezar con 2 × 4 MB
  (87 000 vértices por fotograma) y registrar el máximo usado. **[medir]**
- El 2D usa su anillo de 16 384 vértices; las primitivas del GS en pelea van a otro igual con `gs.vp`.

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

- Constantes 0..23 = primeros 24 cuádruples de la memoria de VU1, tal cual: una llamada a
  `rsxLoadVertexProgramParameterBlock` por tira, solo si cambian. 24..30 = estado del dibujo (`scene.cgh`).
- **Ninguna constante de fragmentos**: en el RSX viven dentro del código y cambiarlas obliga a reescribirlo por dibujo. La
  función de textura (TFX/TCC) llega por interpoladores.
- El color va en TEXCOORD1 con 1,0 = 0x80, porque COLOR satura en 1,0 (mismo motivo que en `menu2d`).
- Diferencia conocida: el GS interpola el color en pantalla y el RSX con perspectiva. Se ve en triángulos grandes y
  cercanos. El PC hace lo mismo que el RSX; solo se corrige si una captura lo pide.

## 6. Texturas

- Se reutiliza de `gs_rsx2d.c`: expansión de texel, clave por contenido y paleta, y texturas sueltas. Hay que sacar esas
  funciones de `static` a una cabecera común; no copiarlas.
- **En 3D, siempre textura suelta, no atlas**: escenarios y luchadores usan repetición (`CLAMP`) y filtrado.
- Presupuesto: 64 MB actuales y 256 ranuras. El PC admite muchas más; Vita usa 384. Empezar con 512 ranuras y registrar
  expulsiones. **[medir]**
- Alfa: hoy `expand_texel` lleva 0x80 a 0xFF y satura lo mayor. Con texturas de GS, el shader espera el alfa **sin
  tocar** (`k = 255/128`); si se reutiliza la expansión actual, `k = 1` y se pierde lo que pase de 0x80. Decidir una vez.
- Una textura no se sobrescribe hasta que el RSX termina el fotograma que la usa (regla ya vigente en el 2D).

## 7. Estado del GS en el RSX

| GS | RSX |
|---|---|
| `ALPHA` (A−B)·C+D | Tabla de `blend_key`: factores {0, 1, C, 1−C} y ecuación ADD / SUBTRACT / REVERSE_SUBTRACT; alfa ONE, ZERO |
| C = As, Ad, FIX | SRC_ALPHA, DST_ALPHA, CONSTANT_ALPHA (`rsxSetBlendColor`) |
| As > 0x80 | `stsel.w = 1`: el shader multiplica por el alfa y el factor de origen es ONE |
| `TEST.ATE` | `rsxSetAlphaFunc` con referencia (AREF − 0,5)·255/128. Solo AFAIL = KEEP, como el PC. **[medir]** |
| `TEST.ZTST`, `ZBUF.ZMSK` | `rsxSetDepthFunc`, `rsxSetDepthWriteEnable` |
| `FRAME.FBMSK` | `rsxSetColorMask` por canal completo. Máscaras parciales: contar y omitir |
| `TEST.DATE`, `FBA` | **Bit 0 de la plantilla** = bit 7 del alfa, como en Vita |
| `SCISSOR` | `rsxSetScissor` |

- **Por qué plantilla y no un segundo destino de color como el PC:** el bit 7 no cabe en un alfa donde 0x80 ya es 1,0. Un
  segundo destino (MRT) doblaría la escritura de cada píxel; la plantilla ya viene en Z24S8.
- Además resuelve la sombra plana: DATE + FBA con `EQUAL 0` y `REPLACE 1` oscurece cada píxel una sola vez.
- Límite: el bit es por dibujo, no por píxel, cuando el alfa varía dentro del triángulo. Vita vive con ello.

## 8. Pases con versión propia

El PC descarta los que dependen de la memoria de la PS2 (`draw_state`) y los sustituye. En el RSX:

| Pase | En el RSX |
|---|---|
| Tablas de color por profundidad (niebla, tinte) | Leer Z24S8 como A8R8G8B8: el byte alto indexa una textura 256×1. Dos lecturas. **[medir]** |
| Contorno (marca 0x7F, efecto 1) | Copia de los identificadores del alfa y un programa de bordes |
| Brillo | Cadena 0x150 → 0x170 → 0x1F6 ↔ 0x1F8 con sprites normales; bordes con `CLAMP_TO_EDGE` |
| Sombra en el suelo | Página 0x150 como textura en `vu6` |
| Fundido entre planos | `rsxSetTransferImage` de la imagen a 0x1FF |
| Fotogramas de vídeo | Subida a textura y un cuadro, como hoy |

No se portan: paquetes de texturas, luz de borde de los mods, muestreo por bloques, interpolación a más de 60.

## 9. Orden de construcción

Cada paso termina con una captura comparada con el software en la misma escena.

1. **Escenario sin textura**: destino Z24S8, anillo, `vu4`, `GsGpu_Draw` solo para borrados. Primera imagen 3D; valida
   matrices, profundidad y tiras. Aquí se hacen los **[medir]** de la sección 3.
2. **Escenario con textura**: caché compartida, repetición, prueba de alfa.
3. **Luchadores**: `vu0` capas 0 y 1. Valida huesos y empates de profundidad.
4. **Primitivas del GS con profundidad y HUD**: `gs.vp`. La pelea ya es jugable.
5. **Mezclas**, máscaras y plantilla; capas 2 a 5 de `vu0`. (3.4)
6. **Sombra en el suelo**: página 0x150 y `vu6`. (3.4)
7. **Contorno, tablas por profundidad, brillo y fundido.** (3.4 y 3.5)
8. **Rendimiento**: `gcmSetTileInfo` y `gcmBindZcull` para la imagen, `rsxClearSurface` en vez del sprite de borrado,
   geometría fija del escenario en memoria de vídeo por contenido (lo hizo Vita), registros de media precisión. (3.7)

## 10. Memoria de vídeo (256 MB)

Pantalla 2 × 3,5 MB (720p), imagen y profundidad 2 MB, destinos de trabajo 1,5 MB, anillos 9 MB, texturas 64 MB: unos 84 MB.
Queda margen para la geometría del escenario (16 MB en Vita) y para ampliar texturas.

## 11. Riesgos

- El orden de bytes al leer Z24S8 como color y el comportamiento de la plantilla pueden diferir entre RPCS3 y la consola.
- Muchas tiras cortas: cada una cuesta unos 400 bytes de constantes. El búfer de órdenes es de 4 MB: contar por fotograma.
- `gs_vu1.c` se compila con coma flotante por software; el intérprete que queda para lotes raros será lento hasta que entre
  en la lista `hard_float` de `ps3port.py`.
