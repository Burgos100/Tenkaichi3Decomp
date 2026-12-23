# Rendimiento: qué cuesta y qué queda por ganar

Cada cifra dice de dónde sale: **consola** (registro de una PS3 Slim con la compilación 56b4b59), **modelo** (la
pelea bajo qemu contada instrucción a instrucción con las latencias del PPE, cachés perfectas:
`port/tests/ps3spu/draw.sh`), **calculado** o **supuesto**. RPCS3 no predice la consola: el mismo dibujo le cuesta un
tercio. Sirve para saber si algo funciona, no para decidir en el PPU.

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
El modelo da 13,5 ms para esa misma lista: los otros 28 son memoria (fallos de la caché de segundo nivel, unos 400-500
ciclos cada uno, y escrituras en memoria de vídeo, que no tiene caché).

## Hecho

- **Hilo de dibujo** (`draw_thread=0` lo quita). El paso cuesta el mayor de lógica y dibujo, no la suma. Calculado:
  unas 22 imágenes por segundo en vez de 12, sin contar lo demás. `gs_core.c`, «The drawing's thread».
- **memcpy con la unidad vectorial** (`ps3memcpy.c`). El de newlib iba byte a byte si las dos direcciones no eran
  múltiplos de 8, y era la mitad de todas las instrucciones del dibujo: de 44,3 a 25,2 millones por lista, de 43,3 a
  30,8 millones de ciclos (modelo): unos 3,9 ms menos por imagen.
- **Orden de las instrucciones para un PPU en orden** (`tune-cpu=a2`) y sin puntero de marco: 2 % menos de ciclos
  (modelo) y 2,5 % menos de código. LLVM no tiene modelo del Cell; el del A2 es el más parecido.
- **Mallas que se quedan en memoria de vídeo** y estado del RSX recordado: `render3d.md`.

## Lo que queda, por orden

| | Cuesta hoy | Por qué se ganaría | Esfuerzo | Riesgo |
|---|---|---|---|---|
| 1. Medir otra vez en la consola | | lo de arriba cambia el reparto entero | nada | nada |
| 2. El VIF sin leer lo que no cambió | 10,2 ms dibujado y 4,8 saltado (consola) | el 95 % de una lista es igual que la anterior; un SPU resume 2,5 MB en unos 0,3 ms (calculado) y dice qué bloques cambiaron | medio | medio: una suma que coincide por azar |
| 3. Saltar pasos más baratos | 8,2 ms (consola) | de un paso saltado solo hacen falta las subidas y los registros | medio | medio: estado que se queda viejo |
| 4. Texturas en un SPU | 1,1 ms de media (consola), pero en picos | descodificar es trabajo de 16 en 16 bytes sin decisiones | medio | bajo |
| 5. Órdenes del RSX en un SPU | 20,3 ms (consola) antes de las mallas | el DMA escribe en vídeo sin parar al PPU | alto | alto: `gs_rsx3d.c` entero en 256 KB |
| 6. Reiniciar el anillo de órdenes sin esperar al chip | hasta 6,5 ms una de cada seis imágenes (calculado) | lo siguiente cabe delante de lo que el chip lee | bajo | medio |
| 7. Imagen intermedia para 60 | una imagen más por paso | la lógica sigue a 30; el PC lo hace (`GsGpu_Interp*`) | alto | medio, y un refresco más de retraso |

Para 30 imágenes por segundo el dibujo tiene que bajar de 33 ms; para 60 con pantalla dividida, de 16 con listas de
5 MB en vez de 3. Lo segundo no sale sin 2, 3 y 7.

## Lo que no merece la pena

- **-mcpu=a2 o pwr6**: usan instrucciones que el Cell no tiene (`isel`, `fcfids`, `lfiwax`...). Quitándolas una a una
  queda un 1 % sobre `tune-cpu`.
- **-O3** en `gs_core.c` y `gs_vu1.c`: 0,02 % (modelo).
- **Resumir menos memoria**: `Gs_PageHash` llama la atención en el modelo, pero en la consola son 1,2 ms.
- **Juntar dibujos con el mismo estado**: el de Vita no ganó; aquí casi todos cambian de textura.
- **El chip gráfico**: no es el límite.

## Cómo medir

- `test_console_log=1`: cada tramo de pelea con sus partes, y al arrancar dos líneas «medidas» con lo que cuestan en
  esa consola las escrituras en vídeo, las copias, una línea de memoria, los cerrojos y un SPU (`ps3bench.c`).
- `test_bench=N`: dos combates iguales en todas las compilaciones, uno entero y otro dividido.
- `port/tests/ps3spu/draw.sh`: instrucciones y ciclos de una lista guardada, por función.
