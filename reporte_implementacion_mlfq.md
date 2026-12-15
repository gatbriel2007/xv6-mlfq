# Reporte de Implementación y Evaluación de MLFQ en XV6

## 1. Integrantes y contribuciones
* **[COMPLETAR: Nombre completo Integrante 1]:** [COMPLETAR: Ej. Implementación de las colas MLFQ, descensos, bloqueo/despertar y priority boost en `kernel/proc.h`, `kernel/proc.c` y `kernel/trap.c`].
* **[COMPLETAR: Nombre completo Integrante 2]:** [COMPLETAR: Ej. Selección en compilación (`Makefile` y `kernel/main.c`), instrumentación de trazas/tiempos, integración de `user/mlfqtest.c`, calibración y análisis comparativo].

---

## 2. Entorno y versiones
* **Repositorio oficial de referencia:** `https://github.com/mit-pdos/xv6-riscv`
* **Rama de entrega:** `MLFQ`
* **Commit base de referencia:** `fa2ddcb` (`usertests: bound the zero-length pipe read regression test`)
* **Emulador QEMU:** `qemu-system-riscv64` versión `10.2.1` (`1:10.2.1+ds-1ubuntu3.1`)
* **Compilador cruzado RISC-V:** `riscv64-linux-gnu-gcc` versión `15.2.0` (`Ubuntu 15.2.0-16ubuntu1`)
* **Sistema anfitrión y configuración:** Ubuntu sobre WSL2 (Windows), ejecutando todas las demostraciones y mediciones con **una CPU virtual (`CPUS=1`)**.

---

## 3. Reglas y parámetros implementados
Se implementó un planificador *Multi-Level Feedback Queue* (MLFQ) con **tres colas de prioridad** y recuperación periódica global:

1. **Colas y quantums (Sección 3.1):**
   * `Q0` (prioridad alta): quantum máximo de **5 ticks** de CPU.
   * `Q1` (prioridad media): quantum máximo de **10 ticks** de CPU.
   * `Q2` (prioridad baja): quantum máximo de **15 ticks** de CPU.
   * El contador `ticks_used` aumenta únicamente cuando el proceso está en estado `RUNNING` al atender una interrupción de reloj (`CPUS=1`).
2. **Ingreso y selección (Sección 3.2):**
   * Todo proceso nuevo (`userinit` y `kfork`) ingresa al **final de `Q0`** con `qlevel = 0` y `ticks_used = 0`, sin heredar prioridad ni consumo del padre; `exec` no reinicia estos valores.
   * El planificador elige siempre el primer proceso `RUNNABLE` de la cola no vacía de mayor prioridad (`Q0 > Q1 > Q2`), aplicando Round Robin dentro de cada cola.
3. **Agotamiento de quantum y descenso (Sección 3.3):**
   * Al acumular `5` ticks en `Q0`, pasa al final de `Q1` con `ticks_used = 0`.
   * Al acumular `10` ticks en `Q1`, pasa al final de `Q2` con `ticks_used = 0`.
   * Al acumular `15` ticks en `Q2`, permanece en `Q2`, rota al final de dicha cola y reinicia `ticks_used = 0`.
4. **Bloqueo, despertar y cesión voluntaria (Sección 3.4):**
   * Al bloquearse (`sleep`), conserva su `qlevel` y `ticks_used` fuera de las colas de listos; al despertar (`wakeup`), vuelve al **final de su misma cola** con su presupuesto restante. Si cede voluntariamente la CPU (`yield`), también conserva nivel y consumo y vuelve al final de su cola.
5. **Prevención de inanición — *Priority Boost* (Sección 3.5):**
   * Cada **100 ticks del reloj global** (`ticks % 100 == 0`), todos los procesos `RUNNABLE` y el proceso `RUNNING` suben a `Q0` con `ticks_used = 0`.
   * `Q0` se reconstruye concatenando los listos de las antiguas `Q0`, `Q1` y `Q2` en orden relativo y agregando al final al proceso que estaba en ejecución. Los procesos `SLEEPING` no participan.
   * Si en un múltiplo de 100 coincide un vencimiento de quantum, se contabiliza el tick y se aplica la recuperación a `Q0` sin descenso adicional.
6. **Desalojo por prioridad (Sección 3.6):**
   * Si aparece un proceso listo en una cola de mayor prioridad que el proceso en ejecución, se marca `need_resched = 1` con motivo `YIELD_PREEMPT` para ceder CPU en la interrupción de reloj. El desplazado conserva nivel y consumo y queda **al frente de su cola** (`mlfq_enqueue_head`).

---

## 4. Diseño e implementación

### 4.1. Archivos modificados y nuevos
No se crearon archivos `.c` o `.h` adicionales en el kernel: toda la lógica de planificación y sincronización se integró dentro de `kernel/proc.h`, `kernel/proc.c`, `kernel/trap.c`, `kernel/defs.h` y `kernel/main.c` para mantener centralizados los candados (`p->lock` y `mlfq_lock`) y no alterar la lista de objetos del kernel en el `Makefile`.

| Archivo | Estado | Finalidad |
| :--- | :---: | :--- |
| `Makefile` | Modificado | Define `SCHEDULER` (`RR` por defecto, `MLFQ` o error de compilación) y `TRACE` (`0` por defecto, `1` habilita trazas), pasando `-DSCHEDULER_RR`/`-DSCHEDULER_MLFQ` y `-DTRACE_ENABLED`. Añade `$U/_mlfqtest` a `UPROGS`. |
| `kernel/main.c` | Modificado | Imprime al arrancar `scheduler: RR` o `scheduler: MLFQ (Q0=5, Q1=10, Q2=15, boost=100)`. |
| `kernel/proc.h` | Modificado | Añade a `struct proc` los campos `qlevel`, `ticks_used`, `in_queue`, `need_resched`, `yield_reason`, `t_creacion` y `t_terminacion`. |
| `kernel/defs.h` | Modificado | Declara `void mlfq_tick(void);` para invocarla desde `clockintr()`. |
| `kernel/trap.c` | Modificado | Llama a `mlfq_tick()` en `clockintr()` (`cpuid() == 0`) y condiciona `yield()` en `usertrap()` y `kerneltrap()` a `myproc()->need_resched` bajo `SCHEDULER_MLFQ`, conservando `RR` intacto. |
| `kernel/proc.c` | Modificado | Implementa las tres colas circulares (`mlfq_q[3][NPROC]`), `mlfq_lock`, selección en `scheduler()`, contabilización/descensos/boost en `mlfq_tick()`, conservación en `sleep()`/`wakeup()`, reencolado en `yield()`, `trace_event()` y registro `[TIME]` en `kexit()`. |
| `user/mlfqtest.c` | Nuevo | Programa de prueba con tres hijos de cálculo intensivo (`1:2:4`) sincronizados por una tubería (`gate`). |
| `evidencias/*.log` | Nuevo | Registros `evidencia_mlfq.log`, `evidencia_rr.log`, `tiempos_mlfq.log` y `tiempos_rr.log`. |
| `reporte_implementacion_mlfq.md` | Nuevo | Documentación técnica, evidencias comentadas y comparación temporal. |

### 4.2. Sincronización y fragmento relevante (`kernel/proc.c`)
Para evitar interbloqueos (*deadlocks*), siempre se adquiere primero `p->lock` y después `mlfq_lock`. El campo `in_queue` evita inserciones duplicadas en las colas.

```c
  // Regla 3.5: Priority boost cada 100 ticks del sistema
  if (cur_ticks > 0 && (cur_ticks % 100) == 0) {
    // Reconstruye Q0 concatenando antiguas Q0, Q1 y Q2 en orden relativo
    // y ubica al final al proceso RUNNING sin descenso adicional.
    ...
    return;
  }

  // Reglas 3.3 y 3.6: Agotamiento de quantum o desalojo por prioridad
  if (p != 0) {
    acquire(&p->lock);
    if (p->state == RUNNING) {
      int qmax = mlfq_quantum(p->qlevel);
      if (p->ticks_used >= qmax) {
        int old_q = p->qlevel;
        int new_q = (old_q < 2) ? (old_q + 1) : 2;
        int used_before = p->ticks_used;
        p->qlevel = new_q;
        p->ticks_used = 0;
        p->need_resched = 1;
        p->yield_reason = YIELD_QUANTUM;
        trace_event(p->pid, "DEMOTE", old_q, new_q, used_before, "QUANTUM");
      } else {
        acquire(&mlfq_lock);
        int preempt = mlfq_has_higher_prio(p->qlevel);
        release(&mlfq_lock);
        if (preempt) {
          p->need_resched = 1;
          p->yield_reason = YIELD_PREEMPT;
        }
      }
    }
    release(&p->lock);
  }
