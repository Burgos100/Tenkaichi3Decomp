# Float por hardware en el PPU (tareas 2.1 a 2.3)

Marcas: **[medido]** comprobado aquí con el código del repositorio; **[leído]** visto en
el código de otro proyecto; **[sin comprobar]** pendiente de una consola.

## Qué quedó hecho (tarea 2.3)

`BT3_FLOAT` elige al compilar cómo se calculan y se pasan los floats; el valor por defecto está en `port/ps3/env.sh`.
Cambia la ABI de todos los objetos, así que se recompila todo.

| `BT3_FLOAT` | Qué es | Frente al PC, bajo qemu **[medido]** |
|---|---|---|
| `soft` | el build anterior: mismo código máquina | es la referencia |
| **`exact`** (por defecto) | FPU del PPU con la resta y la división de la PS2 | iguales bit a bit: demo (1.353 tics), KO (447) y los 81 combates del roster (17.942 estados, frente a `soft`) |
| `fast` | igual, con la resta del PPU | demo y KO: mismos azar, vida, ki y acciones en cada tic; la posición se aparta 0,12 en la pelea y 1,0 al final de la demo |

**Por qué `exact`:** la rápida solo ahorra 0,1 ms por imagen, y la exacta es la única que puede compararse con el PC.

### Después **[medido en RPCS3, que no predice los tiempos de la consola]**

Demo entera, `test_demo=1,test_pads=1,test_draw_every=60`, tres ejecuciones intercaladas; media de `rest`:

| Build | ms de lógica por imagen | Segundo más caro |
|---|---|---|
| `soft` | 10,75, 10,85, 10,88 | 14,8 |
| `exact` | 1,65, 1,65, 1,68 | 2,1 |
| `fast` | 1,56, 1,56, 1,54 | 1,9 |

(La tabla «De dónde partimos» da 13,7 a 16,3 ms al software; se midió otro rato, con más cosas en marcha en el PC y antes de
unir los efectos por RSX. No se aisló la causa: la comparación válida es esta, hecha a la vez.)

Reparto bajo qemu con `exact`: las rutinas de float pasan a ser el 3,5 % del trabajo. `vu0_a.c` 12, `vu0_b.c` 12, `stg_a.c` 10,
`bobj_a.c` 9, `math3d.c` 7, `gs_core.c` 5. Por función: `Mtx_Mul` 7, `StgFrustum_TestPart` 7, `Quat_ToMtx` 5, `draw_sprite` 5.
Ya no hay un punto caliente único.

### Cómo funciona

- `port/tools/ps2float.py` sustituye en el IR ya optimizado `fadd`, `fsub`, `fdiv` y las conversiones sin signo de `float`
  por funciones en línea. Se detiene si queda una operación vectorial o una `a*b+c` fundida.
- `port/ps3/ps2float.h` da a `vu0_a.c` y `vu0_b.c` la aritmética de la VU0, que solo trunca: es igual en las dos variantes.
- La división redondea al más cercano solo durante el `fdivs`; `x/0`, `0/0` y el desbordamiento van a la rutina entera,
  así que ninguna división deja un NaN.
- El hilo del juego trunca (RN=01, `plat_mem.c`). El dibujo (`Port_GsVif1Chain`) y la libm de la consola vuelven al más
  cercano. Los demás hilos (sonido, carga, textos) solo ejecutan código del port.
- `ps3link.py` para el enlace si un objeto quedó en la ABI vieja.

### Pruebas

- `port/tests/ps3float/run.sh exact|fast [millones]`: cada operación contra el modelo del PC, casos límite y al azar.
  Con 20 millones por operación, 0 errores; en `fast` la suma y la resta se apartan 1 ulp en el 37 % de los casos.
- `port/tests/ps3fight/run.sh`: una pelea con los objetos del build bajo qemu, para comparar con el PC.
- RPCS3, las dos variantes: demo completa, KO hasta el resultado y 81 combates del roster, sin cierres ni bucles.
  Sin `fps_unlock=1`: con él RPCS3 se cae a los pocos combates, también con `soft`: según el código, el anillo de
  órdenes del RSX solo se reinicia al cambiar de imagen (`ps3video.c`).

### En RPCS3 la pelea no es la del PC

Redondea al más cercano y difiere en el último bit desde antes del tic 0. En la demo, las acciones cambian en el tic 812 y
la vida en el 862: la pelea acaba de otra forma, con las dos variantes. `soft` da ahí el estado del PC en la demo y
en el KO: es el que sirve para comparar en RPCS3.

### Sin comprobar

- En una consola: la velocidad, que el PPU obedezca RN, y el coste de cambiar el redondeo en cada división.
- Denormales y operandos con exponente 255 no se imitan. En la demo por software no aparecieron en 330 millones de
  operaciones, y ni ella ni el roster cambian; otros modos del juego no se han mirado.

## Conclusión del estudio (tarea 2.2)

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

## De dónde partimos (tarea 2.1) **[medido]**

La pelea de demostración entera (1.353 tics), con el build por software:

| Medida | Cómo | Resultado |
|---|---|---|
| Lógica por imagen | RPCS3, `test_demo=1,test_draw_every=60`: media de `rest` en las líneas `time: ps3 frame` | 13,7, 13,9 y 16,3 ms en tres ejecuciones; hasta 24 ms en los segundos más caros |
| Reparto por archivo y función | `PROFILE=1 port/tests/ps3fight/run.sh`: los objetos del build bajo qemu, muestreados cada ms | tabla siguiente |
| Operaciones por tic | contadores en las rutinas, mismo programa | 41.000 sumas y restas, 40.000 productos, 39.000 comparaciones, 3.100 divisiones, 11.000 conversiones entre entero y float, 6.900 matriz por vector |

| Parte de la lógica | % |
|---|---|
| Biblioteca vectorial de la VU0: `vu0_a.c` 24, `vu0_b.c` 15, `plat_fastvec.c` 20, y los `double` de `plat_libm.c` que este usa 7 | 66 |
| Sumas, productos y comparaciones del resto del juego (`softfloat_ps2.c`) | 14 |
| `gs_core.c` (preparar y dibujar la única lista) | 4 |
| Biblioteca matemática (`sinf`, `acosf`, `sqrtf`...) | 2 |
| Todo el código propio del juego; el que más, `math3d.c`, 1,5 | 14 |

Las funciones más caras son `Port_FastMtxApply` (20), `add_core` (11), `Sf_MulBits` (6), `Sf_AddBits` (5), `f_mul` (4),
`__extendsfdf2` (3), `op_vmaddabc` (2), `__adddf3` (2) y `fpu_add` (2): cuatro quintos del tiempo son aritmética.
`Port_FastMtxApply` se escribió para calcular con la FPU del PC y aquí corre con `double` por software.
El reparto es trabajo de qemu, que va con las instrucciones ejecutadas; no incluye las esperas del PPU real.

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
| Declaraciones que no casan. 7.566 funciones revisadas, 4 usos malos: `EftBodyFx_Start` y tres de `newlib_libm` | Corregidos (abajo). Las llamadas por puntero no están revisadas |
| NaN o infinito en bucles del juego | Proteger el divisor en toda división |
| Una variable local que el juego no escribe: en la PS2, 0 por ella es 0; aquí puede ser un NaN. La máscara de los indicadores (`HudSprite_DrawAlphaClear`, la z) salía torcida según lo que hubiera en la pila | El código del juego se compila con `-ftrivial-auto-var-init=zero`. Se comprueba compilando con `=pattern` y comparando la pelea |
| Los `double` truncarían (en la PS2 redondean al más cercano) | Solo los usan `menu_za_d.c` y `vu0_b.c`; dejar ahí las rutinas actuales |
| Se da por malo un build bueno por mirar RPCS3 | Conservar el build por software, elegible con una opción |
| Entero↔float pasa por memoria (1.551 `fcfid`, 881 `fctiwz`): paradas en el PPU | Medir antes de optimizar |

## Orden de pasos que se propuso

1. Corregir los fallos de abajo y cerrar 1.8 con el build por software: es la referencia.
2. Añadir la opción a `ps3.py` y `halbuild.sh`; variante exacta; comprobar firmas y que no quede ningún `vmaddfp` ni `fmadds`.
3. Autotest de las primitivas: `qemu-ppc64` con los objetos reales y, en la consola, al arrancar (confirma RN y NI).
4. Una pelea en consola con la variante exacta: estado igual al del PC en los ticks 1, 60 y 300.
5. Medir ms por tick: software, exacta y rápida. Pasar a la rápida solo si la exacta no llega al presupuesto.
6. VU0 en línea escalar; después decidir 2.4 entre SPU y AltiVec según la medida.

## Fallos que aparecieron al estudiar, ya corregidos **[medido]**

- `sinf`/`cosf`/`tanf` daban 0, 1 y 0 con |x| > 201,06, en PS3 y en el PC: `newlib_shim.h` no declaraba `scalbnf` ni
  `copysignf`. Ahora el error no pasa de 2e-7 en todo el rango, y PS3 y PC dan los mismos bits.
- `EftBodyFx_Start`: `FxArg3` medía 16 bytes y `EftBodyFxArg` 12; en big-endian la escala llegaba sin inicializar.
- `btl_cam.c`, `menu_text.c` y `ps3audio.c` llamaban a la libm de la consola, que lee f1 y no r3. `port_libm.h` ya cubre
  esas funciones y `ps3link.py` para el enlace si vuelve a pasar. Al cambiar a hard-float hay que ajustar su `HARD_FLOAT`.
