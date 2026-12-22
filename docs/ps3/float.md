# Float por hardware en el PPU (tarea 2.2)

Estudio, sin aplicar al build. Marcas: **[medido]** comprobado aquí con el código del repositorio; **[leído]** visto en
el código de otro proyecto; **[sin comprobar]** pendiente de una consola.

## Conclusión

Se puede y conviene: los 273 archivos del juego compilan con `+hard-float` sin tocar `src/` **[medido]**. La opción
recomendada es la de Vita (registros de coma flotante en toda la ABI, redondeo a cero, división aparte) con **dos
variantes de la suma**, elegidas al compilar:

- **exacta**: la suma imita el recorte del sumador de la PS2 dentro de la propia FPU. Da los mismos bits que el PC, así
  que demuestra que el cambio de ABI no rompió nada.
- **rápida**: `fadds` directo, como Vita. Se activa después; toda diferencia con la exacta es ya solo el último bit.

El mayor obstáculo es la verificación: **RPCS3 ignora el modo de redondeo**. Su PPU redondea siempre al más cercano,
en el recompilador y en el intérprete (`MTFSF` y `SetFPSCRBit` descartan RN; `FADDS` es una suma normal) **[leído]**.
En RPCS3 el juego por hardware divergirá del PC aunque esté bien. La comparación bit a bit se hace con el build por
software (1.8), con `qemu-ppc64`, que sí respeta RN, o en una consola.

## Qué exige la PS2 y qué da el PPU

Referencia: `port/src/softfloat_ps2.c`, el modelo del PC. Operandos al azar, 20 millones de pares, exponentes a ±8.

| Regla del modelo | PPU con FPSCR a cero (RN=01) | Diferencias **[medido]** |
|---|---|---|
| `mul.s` trunca | `fmuls` | 0 |
| `add.s` de igual signo | `fadds` | 0 |
| Resta: el operando menor conserva un solo bit bajo el último del mayor | `fadds` no recorta | 39 %, siempre 1 ulp |
| La misma, recortando en la FPU (13 instrucciones, sin pasar por enteros) | `fsel`, `fmul`, `fadd`, `fsub`, `frsp` | 0 (sin probar con ceros: -0 + -0 daría +0) |
| `div.s` redondea al más cercano | `fdivs` trunca | 50 % |
| La misma, `q=a/b; t=frsp(q); frsp(t+2(q-t))` | `fdiv` y 5 más | 0 (falla si el cociente es menor que 2^-126) |
| Suma y producto de la VU0: truncan, sin recorte | `fadds`, `fmuls` | 0, por las filas anteriores |
| Desbordamiento: ±FLT_MAX | redondeando a cero, IEEE da FLT_MAX y no infinito | 0 |
| `x/0` y `0/0`: ±FLT_MAX | infinito o NaN | hay que comprobar el divisor |
| Sin denormales | modo no-IEEE (NI) del FPSCR | **[sin comprobar]** en el PPU; solo afecta por debajo de 1e-38 |
| Exponente 255: un número más | infinito o NaN | Vita lo desvía a la rutina exacta solo en la VU0 |
| `cvt.w.s` satura; `cvt.s.w` trunca | `fctiwz` satura; `fcfid`+`frsp` trunca | 0, salvo `u32` ≥ 2^31 (1 ulp) |

Sin cambiar el redondeo (al más cercano) difieren el 25 % de las sumas y el 50 % de los productos: RN=01 es obligatorio.
`lfs`/`stfs` no alteran los bits al copiar, así que mover enteros por registros float es inofensivo.
`frsp` implícito: las instrucciones `…s` redondean una sola vez; no hay doble redondeo.

**AltiVec no sirve tal cual para la VU0 (2.4):** redondea al más cercano y su producto es `vmaddfp`. Un manual del SDK
menciona un «graphics rounding mode» equivalente al de la SPU **[sin comprobar]** cómo se activa. La SPU sí trunca, sin
infinitos ni denormales: es la candidata natural para lotes de vértices.

## Qué hizo Vita **[leído]**

- Todo el juego con la FPU del procesador y la ABI normal; `-ffp-contract=off`.
- `Vita_FloatMode`: redondeo a cero y denormales a cero, **en cada hilo** que ejecuta código del juego.
- `a / b` se reescribe en el texto como `__port_fdiv` (`srcfix.py`), que solo protege el divisor cero. Sin eso, un NaN
  dejaba bucles sin fin. No corrige el redondeo de `div.s`, ni el recorte de la resta en el código del juego: Vita
  acepta divergir del PC en el último bit (`docs/vita/online.md`).
- La VU0 en línea (`vita_vu0_inline.h`) fue la mayor ganancia: 160.000 operaciones por refresco pasaban por tres llamadas.
- Un autotest al arrancar compara las rutinas con sumas calculadas en el PC. Conviene copiar la idea.
- `docs/vita/native.md` trata del renderizador, no del float.

## Prueba de compilación **[medido]**

`ps3.compile_one` sobre el mismo fuente; «hard» = `+hard-float,-altivec` y clang con `-ffp-contract=off`.

| Archivo | Variante | Instrucciones | `.text` | Llamadas soft-float | `bl` totales | Instr. de cálculo FPU |
|---|---|---|---|---|---|---|
| `src/battle/col_b.c` | soft | 6.313 | 25.756 | 727 | 971 | 0 |
| | hard | 3.997 | 16.492 | 0 | 234 | 731 |
| `src/sys/math3d.c` | soft | 3.047 | 12.452 | 456 | 518 | 0 |
| | hard | 1.510 | 6.304 | 0 | 62 | 455 |
| Los 273 del juego | soft | 757.299 | | 17.415 | | |
| | hard | 720.647 | | 0 | | |

El recuento estático se queda corto: cada llamada ejecuta además el cuerpo de la rutina. Bajo qemu, por llamada:
suma o resta ~100 instrucciones, `cvt.s.w` ~110, división ~47, producto ~41, comparación ~32. No son tiempos: el PPU
ejecuta en orden y su FPU tiene mucha latencia; la ganancia real solo la dirá la medición 2.1 en consola.

Dos trampas que la prueba destapó, ambas silenciosas:
1. clang funde `a*b+c` por defecto (196 `fmadds` en `col_b`): un solo redondeo donde la PS2 hace dos.
2. Con hard-float, `llc` activa AltiVec y vectoriza sumas y productos: redondean al más cercano. Hace falta `-altivec`.

## Qué cambia

- **`ps3.py`**: `+hard-float,-altivec` para el juego, la VU0, `newlib_libm` y `port/src`; `-ffp-contract=off` a clang.
  `gs_core.c` conserva AltiVec. Las sumas y divisiones se sustituyen en el IR (`fadd`, `fsub`, `fdiv` de `float`) por
  funciones en línea: cubre todo, sin reescribir texto como Vita.
- **`lower271`**: nada por la ABI. Es el lugar natural para esa sustitución, porque ya recorre cada instrucción.
- **`plat_libm.c`**: `Port_ceilf/expf/logf/fmodf/pow` pasan a firmas `float`/`double` reales, sin devolver infinito ni NaN.
  Las rutinas `__*sf*`/`__*df*` tienen firma entera y siguen sirviendo a cualquier objeto que quede en soft.
- **`halbuild.sh`**: quitar `-msoft-float` de todos. Cruzan `float` por la ABI `Port_WideFactor` y `Port_MenuTextNarrow`.
- **`vu0_a.c`/`vu0_b.c`**: primitivas en línea por `-include`, como Vita.
- **Hilos**: fijar RN=01 al entrar en el hilo del juego (`plat_mem.c`) y en todo hilo que ejecute código de `src/`.

## Riesgos

| Riesgo | Respuesta |
|---|---|
| Un objeto olvidado en la ABI vieja: argumentos basura, sin error al enlazar | Un solo cambio para todos; comparar firmas `define`/`declare` del IR tras compilar |
| Declaraciones que no casan. 7.566 funciones revisadas, 4 usos malos: `EftBodyFx_Start` y tres de `newlib_libm` | Corregirlos antes; **ya fallan hoy** (abajo). Las llamadas por puntero no están revisadas |
| NaN o infinito en bucles del juego | Proteger el divisor en toda división |
| Los `double` truncarían (en la PS2 redondean al más cercano) | Solo los usan `menu_za_d.c` y `vu0_b.c`; dejar ahí las rutinas actuales |
| Se da por malo un build bueno por mirar RPCS3 | Conservar el build por software, elegible con una opción |
| Entero↔float pasa por memoria (1.551 `fcfid`, 881 `fctiwz`): paradas en el PPU | Medir antes de optimizar |

## Orden de pasos (tarea 2.3)

1. Corregir los fallos de abajo y cerrar 1.8 con el build por software: es la referencia.
2. Añadir la opción a `ps3.py` y `halbuild.sh`; variante exacta; comprobar firmas y que no quede ningún `vmaddfp` ni `fmadds`.
3. Autotest de las primitivas: `qemu-ppc64` con los objetos reales y, en la consola, al arrancar (confirma RN y NI).
4. Una pelea en consola con la variante exacta: estado igual al del PC en los ticks 1, 60 y 300.
5. Medir ms por tick: software, exacta y rápida. Pasar a la rápida solo si la exacta no llega al presupuesto.
6. VU0 en línea escalar; después decidir 2.4 entre SPU y AltiVec según la medida.

## Fallos de hoy que aparecieron al estudiar **[medido]**

- `sinf`/`cosf`/`tanf` dan **0** con |x| grande (201 bien, 250 mal): `newlib_shim.h` renombra `scalbnf` y `copysignf` pero
  no los declara, y se llaman con `double` y resultado `int`. El objeto del PC se compila con la misma llamada errónea.
- `EftBodyFx_Start`: `FxArg3` mide 16 bytes y `EftBodyFxArg` 12. En big-endian la escala llega sin inicializar, no 1,0.
- `__builtin_sqrtf` (`btl_cam.c:429`) y `floorf`, `ceilf`, `fminf`, `fmaxf`, `sqrtf` de `menu_text.c` (y `sinf` en
  `ps3audio.c`) van a la libm de la consola, que lee f1 mientras el llamador usa r3. El paso a hard-float lo arregla.
