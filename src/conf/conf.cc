/*
** Copyright 2024,2025 INRIA
**
** Contributors :
** Thierry Gautier, thierry.gautier@inrialpes.fr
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

# include <xkrt/driver/tuning.hpp>
# include <xkrt/utils/min-max.h>
# include <xkrt/conf/conf.h>
# include <xkrt/logger/logger.h>
# include <xkrt/support.h>

# include <assert.h>
# include <ctype.h>
# include <stdbool.h>
# include <stdint.h>
# include <stdio.h>
# include <stdlib.h>
# include <stdlib.h>
# include <string.h>
# include <strings.h>

XKRT_NAMESPACE_USE;

typedef enum    xkrt_parse_status_t
{
    XKRT_PARSE_STATUS_SUCCESS = 0,
    XKRT_PARSE_STATUS_ERROR_INVALID_FORMAT,
    XKRT_PARSE_STATUS_ERROR_OUT_OF_RANGE,
    XKRT_PARSE_STATUS_ERROR_OVERFLOW
}               xkrt_parse_status_t;

/**
 *  XKRT allocators are overlay to driver's allocator.
 *  It can be seen as a memory pooling mechanism portable across vendors.
 *
 *  Internally, it allocates large chunks of virtual memory, and makes it resident.
 *  Then, it allocates sub-chunks in it, returned to the user.
 *
 *  You may configure the allocator through environment variables:
 *      `XKRT_ALLOCATOR_CHUNK_INITIAL=<chunk-size>` define the size of the initial memory chunk allocated.
 *      `XKRT_ALLOCATOR_CHUNK_RESIZE=<chunk-size>`  define the size to use when allocating new chunks.
 *
 *  with the following grammar
 *      <chunk-size> |= <integer> [ <unit> ]
 *      <unit>       |= "B" | "KB" | "MB" | "GB" | "TB" | "%"
 *
 *  Example
 *      XKRT_ALLOCATOR_CHUNK_INITIAL="1024"     # <=> 1 KB
 *      XKRT_ALLOCATOR_CHUNK_INITIAL="50%"      # 50% of the memory total capacity
 *      XKRT_ALLOCATOR_CHUNK_INITIAL="2GB"      # 2GB
 *
 *  If the driver allocation of a chunk fails, the size if reduced until finding an allocation that passes.
 *  If there is no sufficient memory, an OOM termination occurs.
 */
static xkrt_parse_status_t
xkrt_parse_memory_size(
    const char * str,
    xkrt_memory_size_t * size
) {
    if (!str || !size)
        return XKRT_PARSE_STATUS_ERROR_INVALID_FORMAT;

    // 1. Skip leading whitespace
    while (isspace((unsigned char)*str)) str++;
    if (*str == '\0')
        return XKRT_PARSE_STATUS_ERROR_INVALID_FORMAT;

    char *endptr;

    // 2. Relative Path Check
    if (strchr(str, '%'))
    {
        double p = strtod(str, &endptr);
        while (isspace((unsigned char)*endptr)) endptr++;
        if (*endptr != '%') return XKRT_PARSE_STATUS_ERROR_INVALID_FORMAT;

        // Constraint: p in [0..100]
        if (p < 0.0 || p > 100.0) return XKRT_PARSE_STATUS_ERROR_OUT_OF_RANGE;

        size->amount = (xkrt_memory_size_type_t) p;
        size->unit = XKRT_MEMORY_SIZE_UNIT_RELATIVE;
        return XKRT_PARSE_STATUS_SUCCESS;
    }

    // 3. Absolute Path
    unsigned long long v = strtoull(str, &endptr, 10);
    while (isspace((unsigned char)*endptr)) endptr++;

    uint64_t multiplier = 1;
    if (*endptr != '\0')
    {
        char u1 = (char)toupper((unsigned char)endptr[0]);
        char u2 = (endptr[0] != '\0') ? (char)toupper((unsigned char)endptr[1]) : '\0';

        switch (u1) {
            case 'K': multiplier = 1024ULL; break;
            case 'M': multiplier = 1024ULL * 1024; break;
            case 'G': multiplier = 1024ULL * 1024 * 1024; break;
            case 'T': multiplier = 1024ULL * 1024 * 1024 * 1024; break;
            case 'B': multiplier = 1ULL; break;
            default: return XKRT_PARSE_STATUS_ERROR_INVALID_FORMAT;
        }

        // Validate suffix: allows 'K' or 'KB', but not 'KX'
        if (u2 != '\0' && !isspace((unsigned char)u2)) {
            if (u2 != 'B') return XKRT_PARSE_STATUS_ERROR_INVALID_FORMAT;
            // Check if there is a 3rd character that shouldn't be there (e.g., "GBX")
            if (endptr[2] != '\0' && !isspace((unsigned char)endptr[2]))
                return XKRT_PARSE_STATUS_ERROR_INVALID_FORMAT;
        }
    }

    // 4. Overflow Check
    if (multiplier > 0 && v > (uint64_t)-1 / multiplier)
        return XKRT_PARSE_STATUS_ERROR_OVERFLOW;

    size->amount = (xkrt_memory_size_type_t)(v * multiplier);
    size->unit = XKRT_MEMORY_SIZE_UNIT_ABSOLUTE;
    return XKRT_PARSE_STATUS_SUCCESS;
}

static void
__parse_memory_size(
    const char * str,
    xkrt_memory_size_t * size
) {
    xkrt_parse_status_t status = xkrt_parse_memory_size(str, size);
    switch (status)
    {
        case (XKRT_PARSE_STATUS_ERROR_INVALID_FORMAT):
        {
            LOGGER_FATAL("Memory size invalid format: %s", str);
            break ;
        }

        case (XKRT_PARSE_STATUS_ERROR_OUT_OF_RANGE):
        {
            LOGGER_FATAL("Memory size out of range: %s", str);
            break ;
        }

        case (XKRT_PARSE_STATUS_ERROR_OVERFLOW):
        {
            LOGGER_FATAL("Memory size overflows: %s", str);
            break ;
        }

        default:
            break ;
    }
}

static void
__parse_allocator_chunk_initial(conf_t * conf, char const * value)
{
    if (value)
        __parse_memory_size(value, &conf->device.memory_size_initial);
}

static void
__parse_allocator_chunk_resize(conf_t * conf, char const * value)
{
    if (value)
        __parse_memory_size(value, &conf->device.memory_size_resize);
}

static void
__parse_allocator_type(conf_t * conf, char const * value)
{
    if (value)
    {
        if (strcmp(value, "buddy") == 0)
            conf->device.memory_allocator_type = XKRT_MEMORY_ALLOCATOR_TYPE_BUDDY;
        else if (strcmp(value, "freelist") == 0)
            conf->device.memory_allocator_type = XKRT_MEMORY_ALLOCATOR_TYPE_FREELIST;
        else
            LOGGER_FATAL("Invalid allocator type: %s", value);
    }
}

static void
__parse_verbose(conf_t * conf, char const * value)
{
    (void) conf;
    if (value)
        LOGGER_VERBOSE = atoi(value);
}

static void
__parse_merge_copies(conf_t * conf, char const * value)
{
    if (value)
        conf->merge_copies = atoi(value) ? true : false;
}

static void
__parse_kern_per_queue(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_KERN].concurrency = (uint32_t) MAX(atoi(value), 1);
}

static void
__parse_prog_variant_samples(conf_t * conf, char const * value)
{
    if (value)
        conf->device.prog_variant_samples = (uint32_t) MAX(atoi(value), 0);
}

static void
__parse_replay_device_ordering(conf_t * conf, char const * value)
{
    if (value)
        conf->replay_device_ordering = atoi(value) != 0;
}

static void
__parse_prog_grid_tuning(conf_t * conf, char const * value)
{
    if (value)
        conf->device.prog_grid_tuning = atoi(value) != 0;
}

static void
__parse_prog_tuning_report(conf_t * conf, char const * value)
{
    if (value)
        conf->device.prog_tuning_report = atoi(value) != 0;
}

static void
__parse_h2d_per_queue(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_H2D].concurrency = (uint32_t) MAX(atoi(value), 1);
}

static void
__parse_d2h_per_queue(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_D2H].concurrency = (uint32_t) MAX(atoi(value), 1);
}

static void
__parse_d2d_per_queue(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_D2D].concurrency = (uint32_t) MAX(atoi(value), 1);
}

static void
__parse_p2p_per_queue(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_P2P].concurrency = (uint32_t) MAX(atoi(value), 1);
}

static void
__parse_nqueues_fr(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_FD_READ].n = (int8_t) MAX(atoi(value), 0);
}

static void
__parse_nqueues_fw(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_FD_WRITE].n = (int8_t) MAX(atoi(value), 0);
}

static void
__parse_nqueues_h2d(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_H2D].n = (int8_t) MAX(atoi(value), 0);
}

static void
__parse_nqueues_d2h(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_D2H].n = (int8_t) MAX(atoi(value), 0);
}

static void
__parse_nqueues_d2d(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_D2D].n = (int8_t) MAX(atoi(value), 0);
}

static void
__parse_nqueues_p2p(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_P2P].n = (int8_t) MAX(atoi(value), 0);
}

static void
__parse_nqueues_kern(conf_t * conf, char const * value)
{
    if (value)
        conf->device.offloader.queues[XKRT_QUEUE_TYPE_KERN].n = (int8_t) MAX(atoi(value), 0);
}

static void
__parse_ngpus(conf_t * conf, char const * value)
{
    conf->device.ngpus = value ? (uint8_t) atoi(value) : 1;
}

static void
__parse_offloader_capacity(conf_t * conf, char const * value)
{
    if (value)
    {
        conf->device.offloader.capacity = (uint16_t) atoi(value);
        LOGGER_INFO("Set offloader capacity to %d", conf->device.offloader.capacity);
    }
}

static void
__parse_stats(conf_t * conf, char const * value)
{
    if (value)
        conf->report_stats_on_deinit = atoi(value);
}

static void
__parse_p2p(conf_t * conf, char const * value)
{
    if (value)
        conf->device.use_p2p = (bool) atoi(value);
}

static void
__parse_taskgraph_dump(conf_t * conf, char const * value)
{
    if (value)
        conf->taskgraph_dump = (bool) atoi(value);
}

static void
__parse_warmup(conf_t * conf, char const * value)
{
    if (value)
        conf->warmup = (bool) atoi(value);
}

static void
__parse_drivers(conf_t * conf, char const * value)
{
    if (value)
    {
        // only use the listed drivers
        conf->drivers.n = 0;

        // parse driver list
        char * driver_list = strdup(value);             // make a modifiable copy
        char * driver_save;
        char * driver = strtok_r(driver_list, ";", &driver_save);
        while (driver)
        {
            char * driver_name_save;
            char * driver_name  = strtok_r(driver, ",", &driver_name_save);
            assert(driver_name);

            char * nthreads_str = strtok_r(NULL, ",", &driver_name_save);
            assert(nthreads_str);

            int nthreads = atoi(nthreads_str);
            assert(nthreads > 0);

            if (nthreads > XKRT_MAX_THREADS_PER_DEVICE)
                LOGGER_FATAL("Requested too many threads for driver `%s`. Reduce the number of thread, or increase `XKRT_MAX_THREADS_PER_DEVICE` and recompile", driver_name);

            if (conf->drivers.n == XKRT_DRIVERS_MAX || strlen(driver_name) >= sizeof(conf->drivers.list[0].name))
                LOGGER_FATAL("Invalid `XKRT_DRIVERS`");
            conf_driver_t * entry = conf->drivers.list + conf->drivers.n++;
            strcpy(entry->name, driver_name);
            entry->nthreads_per_device = nthreads;

            driver = strtok_r(NULL, ";", &driver_save);
        }
        free(driver_list);
    }
}

static void
__parse_drivers_path(conf_t * conf, char const * value)
{
    if (value)
        conf->drivers.path = value;
}

static void
__parse_register_overflow(conf_t * conf, char const * value)
{
    if (value)
        conf->protect_registered_memory_overflow = atoi(value);
}

static void
__parse_pause_progress_th(conf_t * conf, char const * value)
{
    if (value)
        conf->enable_progress_thread_pause = atoi(value);
}

static void
__parse_busy_polling(conf_t * conf, char const * value)
{
    if (value)
        conf->enable_busy_polling = atoi(value);
}

static void
__parse_progress_thread_spin_time(conf_t * conf, char const * value)
{
    if (value)
    {
        const double ms = atof(value);
        conf->progress_thread_spin_time_ns = ms > 0.0 ? (uint64_t) (ms * 1e6) : 0;
    }
}

static void
__parse_task_wait_spin_time(conf_t * conf, char const * value)
{
    if (value)
    {
        const double ms = atof(value);
        conf->task_wait_spin_time_ns = ms > 0.0 ? (uint64_t) (ms * 1e6) : 0;
    }
}

static void
__parse_task_prefetch(conf_t * conf, char const * value)
{
    if (value)
        conf->enable_prefetching = atoi(value);
}

static void
__parse_tool_path(conf_t * conf, char const * value)
{
    (void) conf;
    /* The tool path is read directly by runtime_t::tool_init() through getenv
     * when the tooling interface is compiled in. This entry only exists so the
     * variable is recognized (and so we can warn otherwise). */
    # if !XKRT_SUPPORT_TOOLS
    if (value)
        LOGGER_WARN("`XKRT_TOOL_PATH` is set but XKRT was not built with the "
                    "tooling interface (`-DUSE_TOOLS=ON`); ignoring.");
    # else
    (void) value;
    # endif
}

void __parse_help(conf_t * conf, char const * value);

extern char ** environ;

typedef struct  conf_parse_t
{
    char const * name;
    void (*parse)(conf_t * conf, char const * value);
    char const * descr;
}               conf_parse_t;

// variables are parsed in-order
static conf_parse_t CONF_PARSE[] = {
    {"ALLOCATOR_CHUNK_INITIAL",          __parse_allocator_chunk_initial,   "Size of the initial chunk of driver's memory for the allocator."},
    {"ALLOCATOR_CHUNK_RESIZE",           __parse_allocator_chunk_resize,    "Size of chunks to use when re-allocating driver's memory."},
    {"ALLOCATOR_TYPE",                   __parse_allocator_type,            "Either 'buddy' or 'freelist'"},
    {"BUSY_POLLING",                     __parse_busy_polling,              "Whether progression threads should pause when there is no tasks and no ready/pending commands"},
    {"CACHE_LIMIT",                      NULL,                              NULL},
    {"D2D_PER_QUEUE",                    __parse_d2d_per_queue,             "Number of concurrent copies per D2D queue before throttling device-thread"},
    {"D2H_PER_QUEUE",                    __parse_d2h_per_queue,             "Number of concurrent copies per D2H queue before throttling device-thread"},
    {"DEFAULT_MATH",                     NULL,                              NULL},
    {"DRIVERS",                          __parse_drivers,                   "Exemple: 'cuda,4;hip,2;host,3' - will enable drivers cuda, hip and host respectively with 4, 2, and 3 threads per device. The host driver is always enabled. Default: all drivers found, with 1 thread per device (4 for the host)."},
    {"DRIVERS_PATH",                     __parse_drivers_path,              "':'-separated directories where to look for driver plugins, before `" XKRT_DRIVERS_DIR "` next to libxkrt.so."},
    {"H2D_PER_QUEUE",                    __parse_h2d_per_queue,             "Number of concurrent copies per H2D queue before throttling device-thread"},
    {"HELP",                             __parse_help,                      "Show this helper"},
    {"KERN_PER_QUEUE",                   __parse_kern_per_queue,            "Number of concurrent kernels per KERN queue before throttling device-thread"},
    {"MEMORY_REGISTER_PROTECT_OVERFLOW", __parse_register_overflow,         "Split memory copies to avoid overflow over registered/unregistered memory that causes cuda to crash"},
    {"MERGE_COPIES",                     __parse_merge_copies,              "Merge memory copies over continuous virtual memory"},
    {"NGPUS",                            __parse_ngpus,                     "Number of gpus to use"},
    {"NQUEUES_D2D",                      __parse_nqueues_d2d,               "Number of D2D queues per device"},
    {"NQUEUES_D2H",                      __parse_nqueues_d2h,               "Number of D2H queues per device"},
    {"NQUEUES_FR",                       __parse_nqueues_fr,                "Number of FR queues per device"},
    {"NQUEUES_FW",                       __parse_nqueues_fw,                "Number of FW queues per device"},
    {"NQUEUES_H2D",                      __parse_nqueues_h2d,               "Number of H2D queues per device"},
    {"NQUEUES_KERN",                     __parse_nqueues_kern,              "Number of KERN queues per device"},
    {"NQUEUES_P2P",                      __parse_nqueues_p2p,               "Number of P2P queues per device"},
    {"OFFLOADER_CAPACITY",               __parse_offloader_capacity,        "Maximum number of pending commands per queue"},
    {"P2P_PER_QUEUE",                    __parse_p2p_per_queue,             "Number of concurrent copies per P2P queue before throttling device-thread"},
    {"PAUSE_PROGRESSION_THREADS",        __parse_pause_progress_th,         "When progression threads have nothing else to do but poll pending commands, put it to sleep until the completion of a random command of a random steam."},
    {"PRECISION",                        NULL,                              NULL},
    {"REPLAY_DEVICE_ORDERING",           __parse_replay_device_ordering,    "When replaying a command graph, launch a device command as soon as its predecessors on devices of the same driver are launched -- its stream waits on their events, so the devices order them -- instead of when the host has seen them complete. Removes the host round trip between dependent device commands. Commands depending on the host or on a device of another driver still wait for completion. Default 1."},
    {"PROG_GRID_TUNING",                 __parse_prog_grid_tuning,          "Device programs whose launch size the runtime may choose (e.g., OpenMP target regions without num_teams): time each candidate block count (the recorded one, and 1, 2, 4, 8, 16 blocks per SM below it) and keep the fastest, with the protocol and sample count of PROG_VARIANT_SAMPLES. 0 keeps the recorded launch size. Default 1."},
    {"PROG_TUNING_REPORT",               __parse_prog_tuning_report,        "Boolean: print every auto-tuning decision of PROG_VARIANT_SAMPLES and PROG_GRID_TUNING when it is made, one line each (choice, program, commands sharing it, best time of each candidate, kept candidate), to the logger's stream even when the logger is compiled out. Default 0."},
    {"PROG_VARIANT_SAMPLES",             __parse_prog_variant_samples,      "Device programs that have both a JIT-compiled and an ahead-of-time implementation (cgir CGIR_JIT_VARIANT=auto): timed launches of each variant to collect before keeping the faster one (by best launch: event timing noise only ever adds time). The first launch of each variant is a discarded warm-up. Launches alternate between the two while measuring, so no work is ever repeated. Command packs (CUDA graphs) holding such programs run unpacked, serialized in dependency order, until every program in them is decided. 0 = do not measure, launch the JIT'd code. The same count applies to the launch sizes of grid-flexible device programs. Default 3."},
    {"PROGRESS_THREAD_SPIN_TIME",        __parse_progress_thread_spin_time, "Time (ms, may be fractional) a progression thread with nothing to do keeps polling before it sleeps on a condition variable. Waking it costs ~5-20 us on the launch path of the next command; spinning keeps the core busy. 0 sleeps after a few polls. Ignored with BUSY_POLLING (never sleeps). Default 0: spinning slowed LULESH +packing ~1.5-2x on GH200/GB300 and helped nothing measured."},
    {"STATS",                            __parse_stats,                     "Boolean to dump stats on deinit"},
    {"TASK_WAIT_SPIN_TIME",              __parse_task_wait_spin_time,       "Time (ms, may be fractional) a thread waiting in a taskwait keeps polling and work stealing before it sleeps with nanosleep backoff."},
    {"TASK_PREFETCH",                    __parse_task_prefetch,             "If enabled, after completing a task, initiate data copies for all its WaR successors that place of execution is already known (else, copies only starts once the successor is ready)."},
    {"TASKGRAPH_DUMP",                   __parse_taskgraph_dump,           "If enabled, dump a taskgraph to a dot file after recording it."},
    {"TOOL_PATH",                        __parse_tool_path,                 "Path to a tooling interface (XKRT-T) shared library exporting `xkrt_tool_start` (requires `-DUSE_TOOLS=ON`)"},
    {"USE_P2P",                          __parse_p2p,                       "Boolean to enable/disable the use of p2p copies"},
    {"VERBOSE",                          __parse_verbose,                   "Verbosity level (the higher the most)"},
    {"WARMUP",                           __parse_warmup,                    "Boolean to enable/disable threads/devices warmup on runtime initialization"},
    {NULL, NULL, NULL}
};

void
__parse_help(conf_t * conf, char const * value)
{
    (void) conf;
    if (value)
    {
        LOGGER_INFO("Available environment variables");
        for (conf_parse_t * var = CONF_PARSE ; var->name ; ++var)
            LOGGER_INFO("  'XKRT_%s' - %s", var->name, var->descr);
    }
}

static void
__parse_with_respect_to_prefix(conf_t * conf, const char * prefix)
{
    static char VAR_NAME_BUFFER[128];

    // check all environment variable and report unknown variables begining by prefix
    const size_t prefix_len = strlen(prefix);
    for (char ** s = environ; *s; ++s)
    {
        if (strncmp(*s, prefix, prefix_len))
            continue ;
        int error = 1;
        char const * ss = strchr(*s, '=');
        size_t len = (size_t) (ss - *s) - prefix_len;

        for (conf_parse_t * var = CONF_PARSE ; var->name ; ++var)
        {
            if (strncmp(*s + prefix_len, var->name, len) == 0)
            {
                if (var->parse)
                    var->parse(conf, ss + 1);
                else
                    LOGGER_IMPL("%s%s", prefix, var->name);
                error = 0;
                break ;
            }
        }

        if (error)
            LOGGER_WARN("Unknown environment variable '%s'", *s);
    }

    // set variables
    for (conf_parse_t * var = CONF_PARSE ; var->name ; ++var)
    {
        if (var->parse)
        {
            snprintf(VAR_NAME_BUFFER, sizeof(VAR_NAME_BUFFER), "%s%s", prefix, var->name);
            var->parse(conf, getenv(VAR_NAME_BUFFER));
        }
        else
            LOGGER_NOT_IMPLEMENTED_WARN(var->name);
    }
}

int
conf_drivers_t::nthreads_per_device(const char * name) const
{
    for (int i = 0 ; i < this->n ; ++i)
        if (strcasecmp(this->list[i].name, name) == 0)
            return this->list[i].nthreads_per_device;

    const bool host = (strcasecmp(name, XKRT_HOST_DRIVER_NAME) == 0);
    if (this->n && !host)
        return 0;
    return host ? 4 : 1;
}

void
conf_t::init(void)
{
    // set default conf
    this->report_stats_on_deinit                = 0;
    this->device.ngpus                          = (uint8_t)-1;
    this->device.memory_allocator_type          = XKRT_MEMORY_ALLOCATOR_TYPE_FREELIST;
    this->device.memory_size_initial.amount     = (memory_size_type_t) 90;
    this->device.memory_size_initial.unit       = XKRT_MEMORY_SIZE_UNIT_RELATIVE;
    this->device.memory_size_resize.amount      = 0;
    this->device.memory_size_resize.unit        = XKRT_MEMORY_SIZE_UNIT_ABSOLUTE;
    this->device.use_p2p                        = true;
    this->device.prog_variant_samples           = 3;
    this->device.prog_grid_tuning               = true;
    this->device.prog_tuning_report             = false;
    this->merge_copies                          = false;
    this->protect_registered_memory_overflow    = true;
    this->enable_progress_thread_pause          = true;
    this->enable_busy_polling                   = false;
    this->progress_thread_spin_time_ns          = 0;            /* off: see the table entry */
    this->task_wait_spin_time_ns                = 200000000;    /* 200 ms */
    this->replay_device_ordering                = true;
    this->enable_prefetching                    = true;
    this->warmup                                = false;
    this->taskgraph_dump                        = false;

    //////////////////
    // drivers conf //
    //////////////////

    this->drivers.n    = 0;
    this->drivers.path = NULL;

    //////////////////
    //  KERNEL CONF //
    //////////////////

    this->device.offloader.capacity = 512;

    // set to -1 so the driver's queue-suggest API fills these values if not
    // set by an env variable
    for (int stype = 0 ; stype < XKRT_QUEUE_TYPE_ALL ; ++stype)
    {
        this->device.offloader.queues[stype].n = -1;
        this->device.offloader.queues[stype].concurrency = 64;
    }

    //////////////////
    //  DEVICE CONF //
    //////////////////
    __parse_with_respect_to_prefix(this, "XKAAPI_");
    __parse_with_respect_to_prefix(this, "XKRT_");

    tuning::configure(this->device.prog_variant_samples, this->device.prog_tuning_report);
}
