# Reglas del Proyecto: Proxy Híbrido D3D12 (MeshEmu + SCSKiller + MeshGroupID)

## Arquitectura obligatoria
1. Un solo `d3d12.dll`: jamás encadenar dos proxies externos. Toda interceptación vive en `src/proxy/`.
2. La carpeta `refs/` es de SOLO LECTURA. Úsala para copiar patrones reales de `SCSKiller` y `MeshEmu`, nunca inventes firmas COM de DirectX 12.
3. El formato binario `shared/mesh_registry.h` (C++) y `tools/registry_schema.py` (Python) deben mantenerse sincronizados byte por byte (little-endian, structs empaquetados con magic header y versión).
4. Seguridad geométrica: si un `MeshGroupID` es desconocido, tiene deformación (skinning/morph) o falla su Layout Hash, caer SIEMPRE al fallback completo Compute+Vertex de MeshEmu.
5. Todo shader rechazado por el driver o fallo de PSO debe volcarse en `logs/failed/` con su `HRESULT`, hash y `MeshGroupID`.
6. Objetivo de pruebas obligatorio: compilar y validar siempre contra `refs/D3D12MeshShaders` antes de probar en cualquier juego.

## Compilación esperada
- C++20 con MSVC / CMake (Windows x64): `cmake -B build -A x64 && cmake --build build --config Release`
- Python 3.10+ para herramientas offline en `tools/` y pruebas con `pytest`.

## Protocolo de relevo (OpenCode <-> Antigravity)
- Al iniciar cualquier sesión, leer **SIEMPRE** `HANDOFF.md` antes que `PROGRESS.md` o `docs/PROGRESS_ARCHIVE.md` (abrir `docs/PROGRESS_ARCHIVE.md` solo si hace falta consultar un detalle histórico de los Hitos 0–5B).
- Al terminar cualquier bloque de trabajo o antes de cambiar de herramienta, actualizar `HANDOFF.md` manteniendo sus 6 secciones fijas y **sin pasar de 80 líneas** (y < 3 KB).
- En Antigravity se puede invocar `/relevo` (`.agents/skills/relevo/SKILL.md`) para refrescar `HANDOFF.md` y revisar `git status` antes de hacer commit.
