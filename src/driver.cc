/*
** Copyright 2024,2025 INRIA
**
** Contributors :
** Thierry Gautier, thierry.gautier@inrialpes.fr
** Joao Lima joao.lima@inf.ufsm.br
** Romain PEREIRA, romain.pereira@inria.fr + rpereira@anl.gov
**
** This software is a computer program whose purpose is to execute
** blas subroutines on multi-GPUs system.
**
** This software is governed by the CeCILL-C license under French law and
** abiding by the rules of distribution of free software.  You can  use,
** modify and/ or redistribute the software under the terms of the CeCILL-C
** license as circulated by CEA, CNRS and INRIA at the following URL
** "http://www.cecill.info".

** As a counterpart to the access to the source code and  rights to copy,
** modify and redistribute granted by the license, users are provided only
** with a limited warranty  and the software's author,  the holder of the
** economic rights,  and the successive licensors  have only  limited
** liability.

** In this respect, the user's attention is drawn to the risks associated
** with loading,  using,  modifying and/or developing or reproducing the
** software by the user in light of its specific status of free software,
** that may mean  that it is complicated to manipulate,  and  that  also
** therefore means  that it is reserved for developers  and  experienced
** professionals having in-depth computer knowledge. Users are therefore
** encouraged to load and test the software's suitability as regards their
** requirements in conditions enabling the security of their systems and/or
** data to be ensured and,  more generally, to use and operate it in the
** same conditions as regards security.

** The fact that you are presently reading this means that you have had
** knowledge of the CeCILL-C license and that you accept its terms.
**/

# include <xkrt/internals.h>
# include <xkrt/runtime.h>
# include <xkrt/logger/metric.h>
# include <xkrt/driver/tuning.hpp>

# include <strings.h>

XKRT_NAMESPACE_USE;

driver_t *
runtime_t::driver_get(
    const driver_index_t index
) {
    assert(index < this->drivers.n);
    return this->drivers.list[index];
}

driver_t *
runtime_t::driver_get_by_name(
    const char * name
) {
    for (driver_index_t index = 0 ; index < this->drivers.n ; ++index)
        if (strcasecmp(this->drivers.list[index]->get_name(), name) == 0)
            return this->drivers.list[index];
    return NULL;
}

device_t *
runtime_t::device_get(
    const device_unique_id_t device_unique_id
) {
    assert(device_unique_id >= 0);
    assert(device_unique_id < this->drivers.devices.n);
    return this->drivers.devices.list[device_unique_id];
}

device_unique_id_bitfield_t
runtime_t::devices_get(const driver_index_t index)
{
    driver_t * driver = driver_get(index);
    assert(driver);
    return driver->devices.bitfield;
}

static inline command_queue_type_t
command_type_to_queue_type(
    cgir::command_type_t ctype
) {
    switch (ctype)
    {
        case (cgir::COMMAND_TYPE_PROG):
        case (cgir::COMMAND_TYPE_PACK):
        case (cgir::COMMAND_TYPE_EMPTY):
            return XKRT_QUEUE_TYPE_KERN;

        case (cgir::COMMAND_TYPE_COPY_H2H_1D):
        case (cgir::COMMAND_TYPE_COPY_H2H_2D):
            return XKRT_QUEUE_TYPE_H2D;

        case (cgir::COMMAND_TYPE_COPY_H2D_1D):
        case (cgir::COMMAND_TYPE_COPY_H2D_2D):
            return XKRT_QUEUE_TYPE_H2D;

        case (cgir::COMMAND_TYPE_COPY_D2H_1D):
        case (cgir::COMMAND_TYPE_COPY_D2H_2D):
            return XKRT_QUEUE_TYPE_D2H;

        case (cgir::COMMAND_TYPE_COPY_D2D_1D):
        case (cgir::COMMAND_TYPE_COPY_D2D_2D):
            return XKRT_QUEUE_TYPE_D2D;

        case (cgir::COMMAND_TYPE_FD_READ):
            return XKRT_QUEUE_TYPE_FD_READ;

        case (cgir::COMMAND_TYPE_FD_WRITE):
            return XKRT_QUEUE_TYPE_FD_WRITE;

        default:
            LOGGER_FATAL("I don't know what queue I should use for that command!");
            return XKRT_QUEUE_TYPE_ALL;
    }
}

/*
 * Launch a host PROG command according to its launch mode. The launcher is the
 * variadic `void(void**)` function; how it is invoked (and when the command
 * completes) depends on `prog.launch_mode`:
 *
 *   - DIRECT     : the calling thread runs the launcher and the command
 *                  completes as soon as it returns.
 *   - TASK_SPAWN : the runtime spawns a task in the calling thread's team that
 *                  runs the launcher; the command completes when that task
 *                  completes. This is how OpenMP outlined task bodies are
 *                  replayed (the task-spawn used to be baked into the launcher
 *                  function itself, which prevented CGIR from fusing them).
 *
 * In both cases the command's completion callback is raised once the program
 * has run, driving the command-graph replay forward.
 */
/* Run a host PROG command's body once, dispatching on its function prototype
 * (see command_prog_function_prototype_t):
 *   - VARIADIC: a JIT'd/fused program on the uniform `void(void**)` shape,
 *     invoked over prog.args (the deduplicated/compacted &value slots).
 *   - KMP: a recorded OpenMP task body that was NOT JIT-compiled; run it directly
 *     through its ahead-of-time libomp routine `fn(gtid, task)`. Recorded bodies
 *     replay with gtid 0 (as the previous replay path did). */
static void
command_prog_run_host_body(command_t * command)
{
    auto & prog = command->prog;
    switch (prog.prototype)
    {
        case cgir::CGIR_COMMAND_PROG_FUNCTION_PROTOTYPE_VARIADIC:
            assert(prog.launcher.variadic.fn);
            prog.launcher.variadic.fn(prog.args);
            break ;

        case cgir::CGIR_COMMAND_PROG_FUNCTION_PROTOTYPE_PACKED:
            assert(prog.launcher.packed.fn);
            prog.launcher.packed.fn((void *) prog.args, prog.args_size);
            break ;

        case cgir::CGIR_COMMAND_PROG_FUNCTION_PROTOTYPE_KMP:
            assert(prog.launcher.kmp.fn);
            prog.launcher.kmp.fn(/* gtid */ 0, prog.launcher.kmp.task);
            break ;

        default:
            LOGGER_FATAL("Unsupported PROG function prototype %d on host", (int) prog.prototype);
    }
}

/*****************************************************************************
 * Host programs: ahead-of-time / JIT variant, and duration                   *
 *                                                                           *
 * A host OpenMP task the `jit` pass recompiled under CGIR_JIT_VARIANT=auto  *
 * keeps its recorded task routine in aot_variant.kmp_fn/kmp_task: the two   *
 * implementations are measured against each other (tuning::CHOICE_VARIANT,  *
 * pooled per (JIT function, task routine)), each launch running one of them *
 * timed with a steady clock. The same clock gives the command's duration    *
 * when it runs while a graph is recorded (COMMAND_FLAG_MEASURE, see         *
 * xkrt/driver/tuning.hpp).                                                  *
 *****************************************************************************/

/* the JIT configuration a command starts with: launching the AOT candidate
 * overwrites it for the launch, so it is saved until the decision */
typedef struct  host_jit_config_t
{
    cgir::command_prog_function_prototype_t prototype;
    decltype(cgir::command_prog_t::launcher) launcher;
}               host_jit_config_t;

/* Install variant candidate `k` on the command. */
static void
host_variant_install(
    command_t * command,
    const host_jit_config_t & jit,
    int k
) {
    auto & prog = command->prog;
    if (k == tuning::VARIANT_CANDIDATE_AOT)
    {
        prog.prototype         = cgir::CGIR_COMMAND_PROG_FUNCTION_PROTOTYPE_KMP;
        prog.launcher.kmp.fn   = prog.aot_variant.kmp_fn;
        prog.launcher.kmp.task = prog.aot_variant.kmp_task;
    }
    else
    {
        prog.prototype = jit.prototype;
        prog.launcher  = jit.launcher;
    }
}

void
XKRT_NAMESPACE::command_prog_run_host(command_t * command)
{
    auto & prog = command->prog;
    tuning::sink_t trial;

    if (prog.aot_variant.kmp_fn != NULL &&
        prog.aot_variant.selected == cgir::CGIR_COMMAND_PROG_VARIANT_UNDECIDED)
    {
        host_jit_config_t jit;
        jit.prototype = prog.prototype;
        jit.launcher  = prog.launcher;

        tuning::pool_key_t key;
        key[0] = (uintptr_t) prog.launcher.variadic.fn;
        key[1] = (uintptr_t) prog.aot_variant.kmp_fn;
        key[2] = 0;

        const int k = tuning::choose(
            tuning::CHOICE_VARIANT, command, key, tuning::VARIANT_CANDIDATES,
            prog.source.content.llvmir.symbol,
            [] (unsigned int c) { return std::string(c == tuning::VARIANT_CANDIDATE_AOT ? "ahead-of-time" : "JIT"); },
            &jit, sizeof(jit), &trial);
        host_variant_install(command, jit, k);
        /* a trial switches the command for this launch only (a command runs on
         * one thread at a time); a decision is for good */
        prog.aot_variant.selected = trial.empty() ? tuning::variant_of(k)
                                                  : cgir::CGIR_COMMAND_PROG_VARIANT_UNDECIDED;
    }

    if (!tuning::measure(command, &trial))
    {
        command_prog_run_host_body(command);
        return ;
    }
    const uint64_t t0 = get_nanotime();
    command_prog_run_host_body(command);
    const uint64_t tf = get_nanotime();
    tuning::record(trial, (double) (tf - t0) * 1e-9);
}

static inline void
command_prog_launch_host(
    runtime_t * runtime,
    command_t * command
) {
    assert(command->type == cgir::COMMAND_TYPE_PROG);

    if (command->prog.launcher.variadic.fn == NULL)
        LOGGER_FATAL("Tried to launch a host program with no compiled, executable functions.");

    /* The body is run via command_prog_run_host, which picks the calling
     * convention from the command's function prototype (a JIT'd/fused VARIADIC
     * program, or a not-yet-JIT'd KMP OpenMP task routine). The launch MODE only
     * decides WHERE it runs: DIRECT on the calling thread, TASK_SPAWN inside a
     * freshly spawned task (so a recorded OpenMP task body re-spawns a task on
     * replay). */

    switch (command->prog.launch_mode)
    {
        case (cgir::CGIR_COMMAND_PROG_LAUNCH_MODE_DIRECT):
        {
            command_prog_run_host(command);
            command->completion_callback_raise();
            break ;
        }

        case (cgir::CGIR_COMMAND_PROG_LAUNCH_MODE_TASK_SPAWN):
        {
            const runtime_t::task_routine_t routine =
                [command] (runtime_t *, device_t *, task_t *) {
                    command_prog_run_host(command);
                    command->completion_callback_raise();   // complete command after the task ran
                }
            ;

            // During replay this command carries the team of the thread that
            // initiated the replay: spawn the host task there so it runs on a
            // host (device == NULL) thread, rather than on the current team -
            // which may be a device team when a device command's completion
            // callback drives the wavefront (the assertion in task_fetch_execute
            // otherwise fires: a non-device task on a device implicit team).

            if (command->replay_team != nullptr)
                runtime->team_task_spawn((team_t *) command->replay_team, routine);
            else
                runtime->task_spawn(routine);

            break ;
        }

        default:
            LOGGER_FATAL("Unknown PROG launch mode %d", (int) command->prog.launch_mode);
    }
}

int
runtime_t::command_submit(
    const device_unique_id_t device_unique_id,
    command_t * command
) {
    device_t * device = this->device_get(device_unique_id);
    assert(device);

    // command is serialized: it must be launched serially on the calling
    // thread, which returns on the command completion
    if (command->flags & COMMAND_FLAG_SERIALIZED)
    {
        LOGGER_DEBUG("Submitting a serialized command of type `%s`",
                command_type_to_str(command->type));

        // currently only support both serialized and synchronous
        assert(command->flags & COMMAND_FLAG_SYNCHRONOUS);

        switch (command->type)
        {
            case (cgir::COMMAND_TYPE_PROG):
            {
                if (device_unique_id == XKRT_HOST_DEVICE_UNIQUE_ID)
                {
                    command_prog_launch_host(this, command);
                    break ;
                }
                // intentionally fallthrough
            }
            case (cgir::COMMAND_TYPE_COPY_H2D_1D):
            case (cgir::COMMAND_TYPE_COPY_D2H_1D):
            case (cgir::COMMAND_TYPE_COPY_D2D_1D):
            case (cgir::COMMAND_TYPE_COPY_H2H_2D):
            case (cgir::COMMAND_TYPE_COPY_H2D_2D):
            case (cgir::COMMAND_TYPE_COPY_D2H_2D):
            case (cgir::COMMAND_TYPE_COPY_D2D_2D):
            case (cgir::COMMAND_TYPE_PACK):
            {
                driver_t * driver = this->driver_get(device->driver_index);
                assert(driver);

                if (driver->f_command_execute == NULL)
                    LOGGER_FATAL("Not supported");
                driver->f_command_execute(device->driver_id, command);
                break ;
            }

            default:
                LOGGER_FATAL("Unsupported command");
        }
    }
    // else, push to a queue
    else
    {
        command_queue_type_t qtype = command_type_to_queue_type(command->type);

        thread_t * thread;
        command_queue_t * queue;
        device->offloader_queue_next(qtype, &thread, &queue);
        assert(thread);
        assert(queue);

        /* commit the (externally-owned) command pointer into the ring (lock-free,
         * multi-producer); it is not pool-owned, so completion won't recycle it */
        queue->commit(command);

        thread->wakeup();
    }

    return 0;
}
