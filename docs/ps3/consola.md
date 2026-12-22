# Probar el juego en una PS3 (Slim con HEN)

**Nadie ha probado todavía esta versión en una consola.** Solo se ha ejecutado en un emulador (RPCS3). Puede quedarse en negro, ir lenta o cerrarse: eso también es un resultado útil.

**¿Puede dañar la consola?** El juego es un programa normal. No instala firmware ni escribe en la memoria interna del sistema (`dev_flash`), y al crear la carpeta se comprueba que el programa no nombre esas rutas ni use esas funciones. Solo escribe en `BT3_REGISTRO` (USB o, si no hay, disco duro) y en su propia partida guardada. Lo peor que esperamos es un cuelgue que se arregla apagando. No es una garantía absoluta: haz antes el paso 1.

## La primera vez

Necesitas un USB en **FAT32** con 3 GB libres, y webMAN MOD funcionando.

1. **Copia tus partidas.** En la PS3: Juego > Utilidad de datos guardados (PS3) > botón triángulo > Copiar, a un USB.
2. **En el PC, copia la carpeta `GAMES`** que te pasamos a la raíz del USB.
3. **Copia los datos de tu disco** dentro de `GAMES\BT3\PS3_GAME\USRDIR\`, en una carpeta llamada `bt3-usa`:
   - Si ya juegas en RPCS3, copia entera la carpeta `dev_hdd0\game\BT3P00001\USRDIR\bt3-usa` de RPCS3. Es lo más fácil.
   - Si partes de la ISO de tu disco (versión americana, SLUS-21678), ábrela con doble clic en Windows y copia `BIN`, `DATA` y `SLUS_216.78`. Faltará la carpeta `game-text`, que lleva las letras del menú de opciones del port; sin ella esos rótulos pueden verse distintos.
4. **Comprueba que queda así:**

   ```
   USB:\GAMES\BT3\PS3_DISC.SFB
   USB:\GAMES\BT3\PS3_GAME\PARAM.SFO
   USB:\GAMES\BT3\PS3_GAME\USRDIR\EBOOT.BIN
   USB:\GAMES\BT3\PS3_GAME\USRDIR\EBOOT.BIN.dat
   USB:\GAMES\BT3\PS3_GAME\USRDIR\bt3-usa\SLUS_216.78
   USB:\GAMES\BT3\PS3_GAME\USRDIR\bt3-usa\DATA\PZS3US1.AFS
   ```

   FAT32 no admite archivos de más de 4 GB. Aquí no hay problema: son 2,8 GB en total y el mayor, `PZS3US1.AFS`, ocupa 1,46 GB (`PZS3US2.AFS`, 1,22 GB). No hay que partir nada.
5. **Expulsa el USB con seguridad** en Windows, conéctalo a la PS3 y enciéndela.
6. **Activa HEN**, carga `BT3` desde webMAN MOD como cualquier otro juego en carpeta y ábrelo.
7. **Deja el USB puesto** mientras juegas: ahí están los datos y ahí se escribe el registro.

Prueba los menús, una pelea y salir con el botón PS > Salir del juego. Con cinco minutos basta.

## Qué pasarnos después

Apaga la consola, lleva el USB al PC y envía la carpeta **`BT3_REGISTRO`**, que está en la raíz del USB. Cada partida deja un archivo pequeño (`registro_001.txt`, `registro_002.txt`...) y nunca borra los anteriores. No hay que activar nada. Cuenta también qué viste y en qué momento.

Si no hay `BT3_REGISTRO` en el USB, dínoslo: significa que el juego no llegó a empezar o no pudo escribir ahí.

## Si algo va mal

- **Se cuelga o queda en negro:** espera un minuto (el registro anota los parones) y prueba el botón PS. Si no responde, mantén pulsado el botón de encendido hasta que se apague. El registro se guarda a cada paso, así que sirve igual.
- **Vuelve al menú enseguida:** casi siempre falta algún dato. El registro dice qué archivo falta o está a medias.
- **Error 80010017:** HEN no está activo. Actívalo otra vez, o reinicia la consola y repite.
- **webMAN no muestra el juego:** comprueba que la carpeta se llama `GAMES`, en la raíz del USB, y actualiza la lista de juegos.

## Cada versión nueva

Copia la carpeta `GAMES` de la actualización sobre la del USB y acepta reemplazar. Son dos archivos (`EBOOT.BIN` y `EBOOT.BIN.dat`), unos 2 MB. Los datos no se vuelven a copiar.

## Quitarlo

Borra `GAMES\BT3` y `BT3_REGISTRO` del USB. Tu partida está en Utilidad de datos guardados, por si también quieres borrarla. Si jugaste sin un USB en el que se pudiera escribir, el juego habrá creado `BT3_REGISTRO` en la raíz del disco duro.

## Plan B: el paquete instalable

Si la carpeta no arranca, está `BT3P00001.pkg`: cópialo a la raíz del USB e instálalo con Package Manager > Install Package Files. Después hay que copiar `bt3-usa` a `/dev_hdd0/game/BT3P00001/USRDIR/` con un gestor de archivos (por ejemplo, el de multiMAN). Se quita como cualquier juego: triángulo > Eliminar.

---

## Para quien desarrolla

Todo sale de `port/ps3/dev/build.sh` y queda en `port/build/ps3`: `usb` (la carpeta), `usb-update` (solo la actualización) y `pkg`. `port/ps3/dev/rundisc.ps1` arranca la carpeta en RPCS3 como disco.

De dónde sale el formato:

| Qué | Fuente |
|---|---|
| Carpeta `GAMES` en `/dev_usb***` | [webMAN MOD, Game Paths](https://github.com/aldostools/webMAN-MOD/wiki/Game-Paths-&-Covers) |
| El juego se ve en `/dev_bdvd`, de solo lectura; el título sale de `PS3_GAME/PARAM.SFO` | [webMAN MOD, `cobra/cobra.c`](https://github.com/aldostools/webMAN-MOD/blob/master/cobra/cobra.c) e `include/mount/mount_cobra.h` |
| HEN anula la comprobación de firma (parches `ECDSA_1`, `ECDSA_2`, `ECDSA_FLAG`) y la de `LIC.DAT` | [PS3HEN, `payload/main.c`](https://github.com/PS3Xploit/PS3HEN/blob/master/payload/main.c) y `payload/storage_ext.c` |
| `CATEGORY` = `DG` en un juego de disco | [RPCS3, `rpcs3/Loader/disc.cpp`](https://github.com/RPCS3/rpcs3/blob/master/rpcs3/Loader/disc.cpp) |
| `make_self` para un juego normal y `make_self_npdrm` para el paquete | [PSL1GHT, `ppu_rules`](https://github.com/ps3dev/PSL1GHT/blob/master/ppu_rules) |
| `PS3_DISC.SFB`, campos de `PARAM.SFO` y cabecera del EBOOT (revisión de claves 1, tipo 4) | comparados con dos juegos de disco originales |

**Solo se puede confirmar en la consola:** que HEN acepte este EBOOT firmado con `make_self` dentro de una carpeta, que webMAN lo muestre y lo monte, que un juego de disco pueda escribir en el USB y en la partida guardada, que baste la velocidad del USB, y que el paquete se instale.
