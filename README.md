# AstreaView

Escaneo 3D distribuido con visualización holográfica (Proyecto Grupal 2, Principios de Sistemas Operativos).

Un iPhone con TrueDepth captura el objeto con Record3D sobre una base giratoria con un anillo ArUco; la reconstrucción TSDF se reparte entre tres nodos conectados con mTLS; el modelo se ve en la PC y en un display Pepper's Ghost controlado por una Raspberry Pi 3 con un driver de kernel propio.

- Diseño: [`plan/implementation-plan.md`](plan/implementation-plan.md)
- Milestones y acciones: [`plan/milestones-and-actions.md`](plan/milestones-and-actions.md)
- Enunciado: [`especificacion.md`](especificacion.md)

## Estructura

| Carpeta | Contenido |
|---|---|
| `driver/holo-io/` | Módulo de kernel `/dev/holo-input` (5 botones GPIO) y overlay de device tree |
| `libholo/` | `libholo.a` (C): único código que abre el driver, y el lector de prueba `holo-reader` |
| `net/` | Red segura en C: `libastrea-net.a`, `astrea-netd` y `astrea-device-agent` (TLS 1.3 con mTLS, OpenSSL) |
| `fusion/` | Núcleo numérico en C: preprocesado, pesos, TSDF y merge exacto (`libastrea-fusion.a`, `astrea-fuse`) |
| `jobs/` | Codec en C de `JOB_ASSIGN` / `JOB_RESULT`, compartido por el worker y el despachador |
| `worker/` | `astrea-worker`: nodo en C que fusiona las vistas que recibe |
| `host/dispatcher/` | `astrea-dispatch`: coordinador en C de la fusión distribuida (reparto, reasignación, merge) |
| `host/service/` | `astrea-host`: servicio en C del host (estado de cámara, visor, `MODEL_PUSH` a la Pi) |
| `host/capture-service/` | Captura: Record3D (USB y `.r3d`), pose ArUco, keyframes (Python) |
| `host/coordinator/` | Preparación del escaneo, mallado, LOD y GLB (Python) |
| `device-agent/` | Lanzador en Python del agente de la Pi |
| `common/` | Mensajes y validación, configuración, anillo ArUco, GLB (Python) |
| `renderer/` | Visor C + raylib, modos `viewer` y `hologram` |
| `pki/` | CA propia y certificados por nodo; `pki/example/` trae un juego de prueba |
| `hardware/` | Generador del anillo ArUco |
| `tests/` | `unit/` (pytest) y `spikes/` (pruebas de viabilidad) |
| `plan/` | Plan de implementación y milestones |
| `docs/` | Solo lo que se pida explícitamente; no se versiona por defecto |

## Máquinas y puertos

| Nodo | Qué corre |
|---|---|
| **Host** (PC) | captura, `astrea-dispatch`, `astrea-worker`, `astrea-host`, visor |
| **Worker B** (laptop) | `astrea-worker` |
| **Pi 3** | driver `holo-io`, `astrea-device-agent`, renderer `hologram` y, opcionalmente, `astrea-worker` |

El host escucha en dos puertos TCP: **7400** (workers, lo abre `astrea-dispatch` mientras reconstruye) y **7401** (agente de la Pi, lo mantiene `astrea-host`). Worker B y la Pi abren la conexión hacia el host. Todo el tráfico va por TLS 1.3 con autenticación mutua.

## Instalación (en cada máquina)

Requisitos: Linux, Python ≥ 3.11 con [uv](https://docs.astral.sh/uv/), `make` y un compilador de C.

```bash
git clone <URL del repositorio> astrea-view && cd astrea-view
make deps         # apt: build-essential, libssl-dev y libzstd-dev (pide sudo)
make build        # libholo, red, fusión, worker, despachador y servicio del host
make sync         # dependencias de Python; en el host: make sync-host
make test         # pruebas unitarias (make test-san las repite con sanitizadores)
```

Solo en el host: la captura por USB necesita `usbmuxd` y la función de transmisión USB de Record3D en el iPhone.

Visor (host y Pi), con CMake ≥ 3.16:

```bash
make renderer                              # host
make renderer RENDERER_PLATFORM=DRM        # Pi (sin escritorio)
```

En Linux de escritorio raylib necesita `libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libgl1-mesa-dev`; en la Pi, `libdrm-dev libgbm-dev libegl-dev libgles2-mesa-dev`.

## Certificados y configuración

`config.toml` es el mismo archivo en todas las máquinas. El que se entrega usa `127.0.0.1` y los certificados de `pki/example/`, así que **todo corre en una sola máquina sin cambios**. Para las tres máquinas reales:

1. En el host, generar una PKI propia (no usar `pki/example/` en la demo):
   ```bash
   pki/make-certs.sh --out pki/out --ip host=<IP del host>
   ```
2. Copiar a cada nodo solo `ca.crt` y su propio `<nodo>.crt` y `<nodo>.key` (`host`, `worker-b`, `pi`) a `pki/out/`. Nunca copiar la clave de otro nodo.
3. En `config.toml` de todas las máquinas: `hub.address = "<IP del host>"`, `hub.bind-address = "0.0.0.0"` y las rutas de `[tls]` apuntando a `pki/out/`.
4. En el host, abrir los puertos: `make open-ports` (usa `ufw`).
5. Verificar los enlaces (el host espera 2 minutos a los tres):
   ```bash
   make net-check-serve                                   # host
   make net-check-connect NAME=worker-b                   # worker B
   make net-check-connect NAME=pi ROLE=device-agent       # Pi (ofrece ChaCha20-Poly1305 primero)
   make net-check-connect NAME=pi ROLE=worker             # Pi
   ```
   El host imprime `TLSv1.3` y el RTT de cada nodo. El protocolo está en `docs/protocol.md`.

## Controlador en la Pi

Con los headers del kernel instalados:

```bash
cd driver/holo-io
make
sudo make install        # módulo, regla udev y overlay
echo "dtoverlay=holo-io" | sudo tee -a /boot/firmware/config.txt
sudo reboot
```

Tras reiniciar, `/dev/holo-input` existe y `dmesg` muestra una sola línea del módulo (`loaded 0.1.0: 5 buttons, debounce 10 ms, repeat 50 ms`). Los cinco botones van entre el GPIO y tierra (BCM 4 derecha, 27 izquierda, 22 zoom +, 23 zoom −, 24 autorrotación). Comprobación (todo pasa por `libholo`):

```bash
libholo/build/holo-reader            # imprime los eventos
libholo/tools/check-presses.sh 100   # 100 pulsaciones deben dar 100 eventos y dropped = 0
```

Tras actualizar el kernel con `apt`, repetir `make clean && make && sudo make install`.

## Ejecución paso a paso

Cada paso corre en primer plano: una terminal por paso. `make help` lista los targets y sus variables.

### 1. Captura (host)

```bash
uv run hardware/aruco-ring/generate-ring.py --out-dir hardware/aruco-ring/out   # anillo para imprimir al 100 %
make stream-check          # vista en vivo del iPhone con la pose del anillo (q para salir)
make capture SCAN=taza     # gire el plato a mano con pausas; q para terminar
```

La sesión queda en `out/scans/taza/`.

### 2. Reconstrucción distribuida

Primero los workers, uno por máquina (cada uno en su terminal):

```bash
make worker NAME=host        # host
make worker NAME=worker-b    # worker B
make worker NAME=pi          # Pi (ofrece ChaCha20-Poly1305 primero)
```

Luego, en el host:

```bash
make reconstruct SCAN=taza WORKERS=3
```

`WORKERS` es cuántos workers espera el despachador. Variables útiles: `VOXEL_MM` (por defecto 0.65 mm; la Pi solo cabe con vóxel grueso, por ejemplo `VOXEL_MM=1.3`), `REFINE` (`azimuth`, `turntable` o `icp`), `JOB_TIMEOUT`, `WAIT` y `OUT`. Si un worker cae o rechaza la rejilla, sus vistas pasan a los demás y el resultado es el mismo. Escribe `out/scans/taza/model/lod-{full,high,low}.glb`.

### 3. Visor y holograma

```bash
make models SCAN=taza        # host: copia lod-low.glb a out/models/taza.glb
make host-service            # host: estado de cámara; envía los modelos a la Pi (o: make host-service SCAN=taza)
make viewer                  # host: ventana del visor
make agent                   # Pi: botones, estado de cámara y modelos recibidos
make hologram                # Pi: arrancar cuando el agente ya instaló un modelo
```

Controles: los botones de la Pi giran (derecha e izquierda), acercan (zoom + y −) y activan la autorrotación. En el visor del host: `A`/`D` giran, `W`/`S` acercan, `R` activa la autorrotación, `N` cambia de modelo y el arrastre del mouse gira. El host es la fuente de verdad: ambos visores muestran el mismo estado.

Las ids de modelo se leen al arrancar `astrea-host`: un modelo nuevo exige reiniciarlo. Los GLB de la reconstrucción son z-up (los targets ya pasan `--up-axis z`).

### 4. Monitor

```bash
make monitor     # htop en cada nodo durante la demostración
```

## Pruebas

```bash
make test        # pytest sobre los binarios en C compilados
make test-san    # compila con AddressSanitizer y UBSan y repite las pruebas
```

Los binarios deben estar compilados (`make build`) antes de `make test`. Las pruebas de `test_config` y `test_secure_link` que revisan el `config.toml` entregado fallan si se modificó para las máquinas reales.

## Spikes de M0

```bash
uv run hardware/aruco-ring/generate-ring.py --out-dir hardware/aruco-ring/out    # anillo imprimible
uv run tests/spikes/0b-ring-pose/synthetic-sweep.py --out-dir out/0b-sweep        # precisión de la pose
uv run tests/spikes/0a-record3d/make-synthetic-r3d.py out/synthetic.r3d          # captura de prueba
uv run tests/spikes/0b-ring-pose/track-ring.py --r3d out/synthetic.r3d           # tracking sobre RGB-D
```

Los pasos con el iPhone, la Pi y la maqueta están en `docs/m0/spike-report.md` (local, no versionado).
