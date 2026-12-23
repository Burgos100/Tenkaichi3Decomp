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
| Chip gráfico | 6,2-7,8 | |

El chip va sobrado y los dos hilos del PPU no se usaban a la vez. Salían 30 pasos y unas 12 imágenes por segundo.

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
| 2. Imagen intermedia para 60 | una imagen más por paso | la lógica sigue a 30 y va en su hilo: en 33,3 ms caben dos imágenes si cada una baja de 16; el PC lo hace (`GsGpu_Interp*`) | alto | medio, y un refresco más de retraso |
| 3. Juntar en memoria las funciones del dibujo | 0,6-0,9 ms de 5-7 (modelo) son fallos de la caché de instrucciones | hoy caen según el orden de los objetos | bajo | bajo |
| 4. Resumir menos veces los mismos bloques | `blk_id` y `Gs_PageHash`, 0,7-1 ms (modelo) | lo más caro que queda | medio | medio |
| 5. Reiniciar el anillo de órdenes sin esperar al chip | hasta 6,5 ms una de cada muchas imágenes (calculado) | lo siguiente cabe delante de lo que el chip lee | bajo | medio |

## Lo que no merece la pena

- **-mcpu=a2 o pwr6**: usan instrucciones que el Cell no tiene (`isel`, `fcfids`, `lfiwax`...). Quitándolas una a una
  queda un 1 % sobre `tune-cpu`.
- **-O3** en `gs_core.c` y `gs_vu1.c`: nada (modelo).
- **Los SPU para el dibujo, por ahora**: lo que iban a quitar (deshacer los vértices, 0,4 ms; copiarlos a vídeo; leer la
  lista, 5 ms) ya no se hace en cada imagen. Lo que queda son 8 millones de instrucciones repartidas en treinta
  funciones llenas de decisiones, que es lo que peor hace un SPU. Volver a mirarlo si la consola dice otra cosa.
- **Juntar dibujos con el mismo estado**: el de Vita no ganó; aquí casi todos cambian de textura.
- **El chip gráfico**: no es el límite.

## Cómo medir

- `test_console_log=1`: cada tramo de pelea con sus partes, y al arrancar dos líneas «medidas» con lo que cuestan en
  esa consola las escrituras en vídeo, las copias, una línea de memoria, los cerrojos y un SPU (`ps3bench.c`).
- `test_bench=N`: dos combates iguales en todas las compilaciones, uno entero y otro dividido.
- `TRACE=1 port/tests/ps3spu/draw.sh`: milisegundos de una lista guardada (`capture.sh`), por función y por motivo:
  trabajo, memoria, vídeo, saltos, código. Los costes se cambian con `PPE_COST`.
