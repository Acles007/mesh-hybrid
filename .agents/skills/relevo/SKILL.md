---
name: relevo
description: Actualiza HANDOFF.md con el estado real del repositorio (<= 80 líneas) y muestra git status listo para commit al cerrar un bloque entre OpenCode y Antigravity.
---

# Skill: `/relevo` (Protocolo de relevo OpenCode <-> Antigravity)

Ejecuta este procedimiento cuando el usuario invoque `/relevo` o pida preparar el cierre de sesión para continuar en otra herramienta.

## Pasos

1. **Inspeccionar el estado real del repositorio** (en PowerShell):
   - Ejecutar `git branch --show-current`, `git log -n 3 --oneline` y `git status -sb`.
   - Revisar brevemente `git diff --stat` para listar con precisión los archivos tocados y no inventar cambios.
2. **Actualizar `HANDOFF.md` en la raíz del proyecto**:
   - Mantener exactamente estas 6 secciones fijas:
     1. `## Última herramienta usada` (indicar `Antigravity` + fecha actual + resumen breve)
     2. `## Rama y último commit` (rama actual, hash corto y mensaje del último commit)
     3. `## Estado actual verificado` (solo lo realmente verificado en esta sesión o ya confirmado en el último hito)
     4. `## Trabajo en curso / archivos tocados` (lista concisa de archivos modificados o pendientes)
     5. `## Siguiente tarea exacta (1-3 pasos)` (1 a 3 pasos concretos y accionables)
     6. `## Comandos de verificación` (comandos PowerShell exactos para compilar/probar)
   - **Restricciones estrictas:** `HANDOFF.md` debe tener **<= 80 líneas** y **< 3 KB**. No volcar logs largos ni historial viejo (el historial Hitos 0–5B vive en `docs/PROGRESS_ARCHIVE.md`).
3. **Verificar límites y estado de Git**:
   - Comprobar el número de líneas y bytes de `HANDOFF.md`.
   - Ejecutar `git status` (y `git diff --stat`) y mostrar el resultado al usuario listo para commit, junto con una sugerencia breve de mensaje de commit si procede.
   - No hacer `git commit` ni `git push` automáticamente salvo que el usuario lo pida explícitamente.
