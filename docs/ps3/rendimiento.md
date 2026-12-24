# Rendimiento: qué cuesta y qué queda por ganar

Cada cifra dice de dónde sale: **consola** (registro de una PS3 Slim con la compilación 56b4b59), **modelo** (una lista
de una pelea dibujada bajo qemu por un PPE imitado, con sus cachés: `port/tests/ps3spu/ppe.c`) o **supuesto**. RPCS3 no
predice la consola: el mismo dibujo le cuesta un tercio. Sirve para saber si algo funciona, no para decidir en el PPU.

## Lo que costaba (consola, un combate normal, por paso de 33,3 ms)

| | dibujado | saltado |
|---|---|---|
| Lógica | 6,3-8,4 ms | igual |
| VIF | 10,2 | 4,8 |
| Programas VU | 3,9 | 0,4 |
| GIF | 4,5 | 2,3 |
| Subidas, resúmenes de memoria y texturas | 2,7 | 0,7 |
| Órdenes del RSX | 20,3 | 0 |
| **Dibujo en el PPU** | **41,7** | **8,2** |
| Chip gráfico, por imagen dibujada | 15-18 | |

Los dos hilos del PPU no se usaban a la vez. Salían 30 pasos y unas 12 imágenes por segundo.

El modelo no está calibrado: solo se han probado dos juegos de costes. Con 800 ciclos por línea de memoria y 25 por
escritura en vídeo da 38,4 ms para una lista así, cerca de esos 41,7; con los que se suelen dar, 400 y 13, da 26,4. Las
líneas «medidas» de la próxima prueba en la consola dirán los de verdad.

## Hecho

- **Hilo de dibujo** (`draw_thread=0` lo quita). El paso cuesta el mayor de lógica y dibujo, no la suma. Calculado:
  unas 22 imágenes por segundo en vez de 12, sin contar lo demás. `gs_core.c`, «The drawing's thread».
- **memcpy con la unidad vectorial** (`ps3memcpy.c`). El de newlib iba byte a byte si las dos direcciones no eran
  múltiplos de 8, y los vértices van a memoria de vídeo, que no tiene caché: 2,1 millones de escrituras sueltas por
  imagen, y ahora 0,15. De 38,4 a 21,3 ms por imagen (modelo; con los costes habituales, de 26,4 a 16,7).
- **Mallas que se quedan en memoria de vídeo** y estado del RSX recordado (`render3d.md`). Con lo anterior, 6,8 ms por
  imagen (modelo; 5,3 con los costes habituales) si la lista se parece a las de antes.
- **Orden de las instrucciones para un PPU en orden** (`tune-cpu=a2`) y sin puntero de marco: 2 % menos de trabajo y
  2,5 % menos de código, que se pierde en el ruido de cómo caen las funciones en la caché de instrucciones.

## Lo que queda, por orden

| | Cuesta hoy | Por qué se ganaría | Esfuerzo | Riesgo |
|---|---|---|---|---|
| 1. Medir otra vez en la consola | | lo de arriba cambia el reparto entero | nada | nada |
| 2. Imagen intermedia para 60 | una imagen más por paso | abajo, «Diseño» | alto | medio |
| 3. Resumir menos veces los mismos bloques | `blk_id` y `Gs_PageHash`, 0,7-1 ms (modelo) | lo más caro que queda | medio | medio |
| 4. Reiniciar el anillo de órdenes sin esperar al chip | hasta 6,5 ms una de cada muchas imágenes (calculado) | lo siguiente cabe delante de lo que el chip lee | bajo | medio |

## Lo que no merece la pena

- **-mcpu=a2 o pwr6**: usan instrucciones que el Cell no tiene (`isel`, `fcfids`, `lfiwax`...). Quitándolas una a una
  queda un 1 % sobre `tune-cpu`.
- **-O3** en `gs_core.c` y `gs_vu1.c`: nada (modelo).
- **Los SPU para el dibujo, por ahora**: lo que iban a quitar (deshacer los vértices, 0,4 ms; copiarlos a vídeo; leer la
  lista, 5 ms) ya no se hace en cada imagen. Lo que queda son 8 millones de instrucciones repartidas en treinta
  funciones llenas de decisiones, que es lo que peor hace un SPU. Volver a mirarlo si la consola dice otra cosa.
- **Juntar dibujos con el mismo estado**: el de Vita no ganó; aquí casi todos cambian de textura.
- **El chip gráfico**: no era el límite entonces; desde la prueba 4 sí lo es (render3d.md).
- **Juntar en memoria las funciones del dibujo**: el código que toca una lista ocupa 70 KB y la caché de instrucciones, 32.
  Puestas en el mejor orden, de 5,29 a 5,18 ms (modelo), y en la consola la comparte además el hilo del juego.

## Diseño: imagen intermedia para 60 (`fps60`, 0 por defecto)

**Estado.** Hecho: la mezcla (`gs_interp3d.c`, `port/tests/ps3interp`), el paso de dos imágenes por paso a la pantalla
(`ps3video.c`, `port/tests/ps3video`) y las órdenes que lo unen (`between` en `gs_rsx3d.c`). Corre en RPCS3 en combates enteros y
divididos, menús, pausa y K.O. Con `fps60=0` las órdenes del RSX y las imágenes son las mismas que sin ella.
**[consola]**, prueba 6, a 448: 54,9 y 51,2 imágenes por segundo la pelea entera, 57,7 la dividida con bordes suaves; llega
a 60 y se cae a ratos. A 720 no hubo intermedias (29,5): el chip tarda 19-26 ms por imagen.

**Por qué se caía.** No por falta de tiempo. Cada paso que salía un poco tarde quitaba la intermedia del siguiente para
recuperar el retraso, y volvía a pasar enseguida; y cada racha lenta la quitaba el doble de rato que la anterior. `ps3video`
con los tiempos de esa prueba lo repite (55,7 y 55,9). Ahora se queda atrás un refresco y solo lo recupera tras 30 pasos
seguidos con sitio, o cuando sobran dos refrescos: **59,9 y 59,8 (simulado; en la consola, sin medir)**. A cambio, el mando
tarda de media 81 ms en vez de 66 en la entera y 73 en la dividida (simulado).

**Qué es.** El juego sigue calculando 30 pasos por segundo. Entre las imágenes n-1 y n se enseña otra con los modelos y la
cámara a medio camino. No se inventa el futuro: hay que tener n antes de enseñar la intermedia.

**Cómo lo hace el PC** (`gs_draw.c`, `interp_*`). Guarda la lista de dibujos, empareja cada bloque de constantes de n con el de
n-1 que dibuja la misma malla (firma de sus primeros vértices; entre iguales, los huesos más parecidos), mezcla las matrices
y vuelve a dibujar todo dos veces. La cámara va por la raíz cuadrada de su cambio, no por la media de las matrices, que
encoge el escenario en los giros. Los efectos, que el juego ya transforma él mismo, se emparejan pieza a pieza.

**Aquí, lo más barato.** No hay lista de dibujos que repetir: están las órdenes del RSX, ya hechas. Mientras se recorre la
lista se anota dónde cae cada bloque de constantes y de qué malla es. Al acabar:
1. n se dibuja como hoy, pero en un búfer que espera;
2. sus órdenes (menos las de la pantalla, que quedan entre la escena y el HUD) se copian a un búfer aparte, se cambian en la
   copia las constantes por las mezcladas y el destino, y el RSX las ejecuta con una llamada (`rsxSetCallCommand`). Ni lista,
   ni estados, ni texturas, ni vértices otra vez. Basta un búfer: el paso siguiente no empieza a dibujar hasta que el RSX
   ha acabado este;
3. el RSX enseña la intermedia y, un refresco después, n. Las esperas van en sus órdenes (`gcmSetWaitFlip` antes de cada
   `gcmSetFlip`), no en el PPU, que solo espera a que el paso anterior esté dibujado. `gcmSetFlipImmediate` no sirve: la
   libgcm del sistema lo rechaza (visto en RPCS3, que la ejecuta tal cual).

**Emparejar.** Una malla que se queda en memoria de vídeo tiene ahí un lugar fijo: ese es su nombre. Lo que se hace nuevo en
cada imagen (programas 94, 104 y la sombra), por la firma del PC. Cada mitad de la pantalla dividida, con su cámara.

| Caso | Qué hace |
|---|---|
| Corte de cámara | sin intermedia: n sale en su lugar. Se sabe por el cambio de la cámara (más de 300 píxeles) o, sin escenario, por los luchadores |
| Teletransporte | la pieza que salta más de media pantalla se queda en n: aparece ya en su destino. Si solo cambia de distancia se ve un paso a tamaño intermedio, como en el PC |
| Malla que no estaba en n-1 | del escenario, con la cámara; de un luchador, en n |
| HUD y textos | los de n en las dos: a 30, como hoy |
| Efectos (polvo, auras, rayos, agua) | primera versión: los de n. **Se verán temblar respecto a lo que rodean** al mover la cámara; la segunda los empareja por piezas, como el PC |
| Cámara que cruza el suelo entre n-1 y n | el PC lo mira triángulo a triángulo; aquí esos vértices están en memoria de vídeo, lentísima de leer. No se mira |

**Retraso del mando: lo decide el usuario.** Desde que se lee el mando hasta que se ve la imagen que responde (calculado con 7 ms
de lógica, 7 de dibujo y 7 de chip; nada de esto está medido en la consola):

| | `late_input=0` (hoy) | `late_input=1` |
|---|---|---|
| `fps60=0` | 50 ms | 33 ms o menos |
| `fps60=1`, la intermedia (medio movimiento) | 50 ms | 33 ms |
| `fps60=1`, la imagen completa | **67 ms** | **50 ms** |

Es decir, un refresco más, contando refrescos enteros. **De media son 24 ms** (`port/tests/ps3video`, pantalla y chip
simulados, los mismos 7 ms: de 22,4 a 46,4 ms desde que empieza el dibujo), porque la intermedia también se dibuja antes.
`late_input` («Low input lag» del PC: el mando se lee al final de la espera y no al principio) lo compensa: las dos cosas
juntas quedan como hoy. En PS3 da la misma pelea y quita los 33 ms de espera entre el mando y la lista
(`port/tests/ps3fight/late.sh`); en la consola está sin probar. Si dibujo y chip no caben en un refresco, con
`late_input=0` son 83 ms.

**Coste por paso.** Los mismos combates en RPCS3 con `fps60` a 0 y a 1; el chip es la suma de las dos imágenes:

| | PPU, la intermedia | Chip, 448 líneas | Chip, 720 líneas | Órdenes copiadas |
|---|---|---|---|---|
| Entera | 0,44-0,48 ms | de 4,2 a 6,6 ms | de 3,5 a 6,4 | 280 KB |
| Dividida | 0,85-0,88 | de 6,7 a 11,5 | de 5,9 a 11,2 | 500 KB |

- PPU: 2,4 ms en el modelo para una lista de pelea entera (de 7,7 a 10,0), de 33,3. En el hilo de dibujo.
- Chip: no cabe. **[medido en la consola]** una imagen a 448 líneas son 23 ms (20 dividida) y dos piden 12 o menos cada
  una. Con `scene_height=720`, cuatro veces los píxeles, sin medir. RPCS3 dibuja con la tarjeta del PC.
- Memoria: ninguna de la principal que quede libre (el sitio de la copia es 1 MB del búfer de órdenes, que ya estaba), 0,5 MB del
  montón de C y dos búferes de pantalla más, 7 MB de vídeo a 720p (calculado; con `scene_height=720` quedan unos 37).

**Cuándo no la hay.** En los pasos que duran un refresco (menús); en un corte de cámara; tras un paso saltado, un cambio de
`scene_height`, una pantalla dibujada por programa, un reinicio de las mallas o una captura para un fundido; y durante un
cuarto de segundo, luego el doble y así hasta 4 s, cuando los pasos salen a más de 37 ms de media con ella. Un paso suelto que
llega tarde atrasa a los siguientes un refresco; cuándo se recupera, arriba.

**Agua y lava del escenario.** El juego las dibuja con sus vértices ya transformados, pegadas al suelo. En la intermedia el
suelo tenía otra cámara y la lava salía a través (Namek destruido). `eft_c.c` y `eft_d.c` las marcan (`GS_PRIM_SURFACE`) y van con
`surf.vp`, que les da la cámara de la intermedia: la mancha pasó del 1,7 % de la imagen al 0,02 % (RPCS3, 136 capturas). Sin
comprobar en la mitad de abajo de la dividida.

**Mirarla.** `test_capture_every=N` guarda en cada captura tres imágenes: la del paso anterior, la intermedia y la de este paso. El
registro cuenta las intermedias y su tiempo de PPU («intermedia»). `port/tests/ps3fight` con `fps60=1` comprueba, orden por orden,
que en la copia solo cambian constantes y el búfer de destino.

## Cómo medir

- `test_console_log=1`: cada tramo de pelea con sus partes, y al arrancar dos líneas «medidas» con lo que cuestan en
  esa consola las escrituras en vídeo, las copias, una línea de memoria, los cerrojos y un SPU (`ps3bench.c`).
- `test_bench=N`: dos combates iguales en todas las compilaciones, uno entero y otro dividido.
- `TRACE=1 port/tests/ps3spu/draw.sh`: milisegundos de una lista guardada (`capture.sh`), por función y por motivo:
  trabajo, memoria, vídeo, saltos, código. Los costes se cambian con `PPE_COST`.

## Prueba 9 (24 de diciembre), pantalla dividida, 60 y bordes suaves

**[consola]** commit fca2a67, contra la prueba 8. Medias de cada resumen:

| Escena | Imágenes por segundo, antes | Ahora | Chip por paso, ahora |
|---|---|---|---|
| 448 y automática | 58,0-58,3 | 59,2 | 16,7-17,2 ms (dos imágenes) |
| 576 | 53,0-53,7 (casi todo sin bordes suaves) | 55,0-55,6 | 25,6-25,8 ms (dos imágenes), 8 % de pasos tarde |
| 720 | 30,8-33,4 | 31,9-32,7 | 19,8-20,2 ms (casi siempre una sola imagen) |

- El hilo de dibujo bajó de unos 23 a unos 20 ms por paso: constantes de 2,9 a 1,0; GIF de 6,6 a 4,8.
- A 720 el chip apenas bajó (21,1 a 19,8-20,2 ms, no los 5-8 que se estimaban) y por eso casi nunca cabe la imagen intermedia: hacen falta unos 15.
- Dónde se va una imagen a 720: efectos 5,3-7,7; bordes suaves y salida 3,3; escenario 1,1-2,4; contorno 1,8; luchadores 1,6; niebla 1,2-1,6; HUD 0,9-1,7.
- Siguiente paso: una escena de 960×720 (un 25 % menos de píxeles) con el HUD a 1280×720, y juntar contorno y bordes suaves.
