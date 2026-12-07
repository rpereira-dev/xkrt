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

# include <xkrt/support.h>
# include <xkrt/runtime.h>
# include <xkrt/internals.h>
# include <xkrt/driver/driver.h>
# include <xkrt/logger/logger.h>
# include <xkrt/memory/allocator/freelist.hpp>
# include <xkrt/memory/allocator/buddy.hpp>
# include <xkrt/utils/min-max.h>
# include <xkrt/sync/spinlock.h>
# include <xkrt/thread/thread.h>

# include <algorithm>
# include <cassert>
# include <cstdlib>
# include <cstring>
# include <cerrno>
# include <climits>
# include <new>
# include <string>
# include <vector>

# include <dirent.h>
# include <dlfcn.h>
# include <strings.h>

# include <xkrt/driver/tuning.hpp>

XKRT_NAMESPACE_BEGIN;

static void
bits_to_str(char * buffer, unsigned char * mem, size_t nbytes)
{
    buffer[8*nbytes] = 0;
    size_t k = 8*nbytes - 1;
    for (int i = (int)nbytes - 1 ; i >= 0 ; --i)
        for (int j = 0 ; j < 8 ; ++j)
            buffer[k--] = (mem[i] & (1 << j)) ? '1' : '0';
}

/* entry point for threads in the driver's team */
static void *
driver_thread_main(
    runtime_t * runtime,
    team_t * team,
    thread_t * thread
) {
    // driver type
    driver_t * driver = (driver_t *) team->desc.args;
    assert(driver);

    // device driver id is the thread tid
    device_driver_id_t device_driver_id = (device_driver_id_t) thread->tid;
    assert(device_driver_id >= 0);
    assert(device_driver_id < driver->devices.n);

    // device global id
    device_unique_id_t device_unique_id = driver->devices.unique_ids[device_driver_id];

    ///////////////////////
    // create the device //
    ///////////////////////

    assert(driver->f_device_create);

    // create the device
    device_t * device = driver->f_device_create(driver, device_driver_id);
    if (device == NULL)
        LOGGER_FATAL("Could not create a device");

    // initialize device attributes
    device->state       = XKRT_DEVICE_STATE_CREATE;
    device->driver_index = driver->index;
    device->driver_id   = device_driver_id;
    device->conf        = &(runtime->conf.device);
    device->unique_id   = device_unique_id;

    // register device to the global list
    runtime->drivers.devices.list[device_unique_id] = device;

    // register device to the driver list
    driver->devices.list[device_driver_id] = device;

    // init device by the driver
    driver->f_device_init(device->driver_id);

    char buffer[512];
    driver->f_device_info(device_driver_id, buffer, sizeof(buffer));
    LOGGER_INFO("  global id = %2u | %s", device_unique_id, buffer);

    /* get total memory and create the allocator */
    if (driver->f_memory_device_info)
    {
        driver->f_memory_device_info(device->driver_id, device->memories, &device->nmemories);
        assert(device->nmemories > 0);

        /* collect capacities for the allocator */
        size_t capacities[XKRT_DEVICE_MEMORIES_MAX];
        for (int i = 0 ; i < device->nmemories ; ++i)
        {
            device_memory_info_t * info = device->memories + i;
            LOGGER_INFO("Found memory `%s` of capacity %zuGB", info->name, info->capacity/(size_t)1e9);
            capacities[i] = info->capacity;
        }

        /* create the allocator (inline in device, no heap allocation) */
        conf_device_t * dconf = device->conf;
        device->allocator_type = dconf->memory_allocator_type;

        switch (dconf->memory_allocator_type)
        {
            case (XKRT_MEMORY_ALLOCATOR_TYPE_FREELIST):
            {
                LOGGER_DEBUG("Creating freelist allocator");
                device->allocator = new (&device->allocator_storage.freelist) freelist_allocator_t(
                    dconf->memory_size_initial,
                    dconf->memory_size_resize,
                    driver->f_memory_device_allocate,
                    driver->f_memory_device_deallocate,
                    device->driver_id,
                    device->nmemories,
                    capacities
                );
                break ;
            }

            case (XKRT_MEMORY_ALLOCATOR_TYPE_BUDDY):
            {
                LOGGER_DEBUG("Creating buddy allocator");
                device->allocator = new (&device->allocator_storage.buddy) buddy_allocator_t(
                    dconf->memory_size_initial,
                    dconf->memory_size_resize,
                    driver->f_memory_device_allocate,
                    driver->f_memory_device_deallocate,
                    device->driver_id,
                    device->nmemories,
                    capacities
                );
                break ;
            }

            default:
                LOGGER_FATAL("Invalid allocator type: %d", dconf->memory_allocator_type);
                break ;
        }
    }

    // wait for all devices of that driver to be in the 'init' state
    assert(device->state == XKRT_DEVICE_STATE_CREATE);
    device->state = XKRT_DEVICE_STATE_INIT;
    pthread_barrier_wait(&driver->barrier);

    // commit
    assert(driver->f_device_commit);
    device_unique_id_bitfield_t * affinity = &(runtime->router.affinity[device->unique_id][0]);
    memset(affinity, 0, sizeof(runtime->router.affinity[device->unique_id]));
    int err = driver->f_device_commit(device->driver_id, affinity);
    if (err)
        LOGGER_FATAL("Commit fail device %d of driver %s", device->driver_id, driver->get_name());
    assert(device->state == XKRT_DEVICE_STATE_INIT);
    device->state = XKRT_DEVICE_STATE_COMMIT;

    // can only have 1 host device, that is the device 0
    assert(driver->index != XKRT_HOST_DRIVER_INDEX || driver->devices.n == 1);

    // print affinity
    for (int i = 0 ; i < XKRT_DEVICES_PERF_RANK_MAX ; ++i)
    {
        device_unique_id_bitfield_t bf = affinity[i];
        constexpr int nbytes = sizeof(device_unique_id_bitfield_t);
        char buffer[8*nbytes + 1];
        bits_to_str(buffer, (unsigned char *) &bf, nbytes);
        LOGGER_DEBUG("Device `%2u` affinity mask for perf `%2u` is `%s`", device->unique_id, i, buffer);
    }

    // init offloader
    driver->device_offloader_init(device);

    // wait for all devices to be in the 'commit' state with the offloader init
    pthread_barrier_wait(&driver->barrier);

    //////////////////////////////////////////////////
    // Fork a team of worker thread for that device //
    //////////////////////////////////////////////////

    // number of thread per device
    int nthreads_per_device = runtime->conf.drivers.nthreads_per_device(driver->get_name());
    assert(nthreads_per_device > 0);

    // the device team args
    device_team_args_t args = {
        .driver = driver,
        .device_unique_id = device_unique_id,
        .device_driver_id = device_driver_id,
        .barrier = {}
    };

    // prepare a barrier, to synchronize threads of that device
    if (pthread_barrier_init(&args.barrier, NULL, nthreads_per_device))
        LOGGER_FATAL("Couldnt initialized pthread_barrier_t");

    // create the device team
    device->team = driver->devices.teams + device_driver_id;

    device->team->desc.args                = &args;
    device->team->desc.binding.flags       = XKRT_TEAM_BINDING_FLAG_NONE;
    device->team->desc.binding.mode        = XKRT_TEAM_BINDING_MODE_COMPACT;
    device->team->desc.binding.nplaces     = 1;
    device->team->desc.binding.places      = XKRT_TEAM_BINDING_PLACES_EXPLICIT;
    device->team->desc.binding.places_list = team->desc.binding.places_list + device_driver_id;
    device->team->desc.master_is_member    = true;
    device->team->desc.nthreads            = nthreads_per_device;
    device->team->desc.routine             = (team_routine_t) device_thread_main;

    runtime->team_create(device->team);     // return from the 'device team'
    runtime->team_join(device->team);

    /////////////////////
    // Teardown driver //
    /////////////////////

    // destroy the allocator (inline storage, explicit destructor call)
    if (device->allocator)
    {
        device->allocator->~allocator_t();
        device->allocator = NULL;
    }

    // delete device
    if (driver->f_device_destroy)
        driver->f_device_destroy(device->driver_id);
    else
        LOGGER_WARN("Driver `%s` is missing `f_device_destroy`", driver->get_name());

    return NULL; // return from the 'driver team'
}

/* Initialize `driver`, of plugin `handle`, and register it with up to
 * `ndevices_requested` devices in total: create the team of its devices,
 * without starting it. Return 0 if registered */
static int
driver_register(
    runtime_t * runtime,
    driver_t * driver,
    const char * name,
    void * handle,
    const device_unique_id_t ndevices_requested
) {
    assert(runtime->drivers.n < XKRT_DRIVERS_MAX);

    driver->name = name;
    driver->index = runtime->drivers.n;
    driver->devices.n = 0;
    LOGGER_INFO("Loading driver `%s`", name);

    if (driver->f_init == NULL || driver->f_init(ndevices_requested - runtime->drivers.devices.n, runtime->conf.device.use_p2p))
    {
        LOGGER_WARN("Failed to load driver `%s`", name);
        return 1;
    }

    runtime->drivers.list[driver->index]    = driver;
    runtime->drivers.handles[driver->index] = handle;
    ++runtime->drivers.n;

    // number of devices for that driver
    assert(driver->f_get_ndevices_max);
    unsigned int ndevices_max = driver->f_get_ndevices_max();
    LOGGER_DEBUG("Driver has up to %u devices", ndevices_max);

    if (ndevices_max == 0)
        return 0;

    driver->devices.n = (device_driver_id_t) MIN(ndevices_requested - runtime->drivers.devices.n, ndevices_max);
    assert(driver->devices.n);

    ////////////////////////////////////////////////////////////////////
    // create a team with 1 thread per device                         //
    // each thread then forks a new team of threads on that device    //
    ////////////////////////////////////////////////////////////////////

    // generate places and global ids
    team_thread_place_t * places = (team_thread_place_t *) malloc(sizeof(team_thread_place_t) * driver->devices.n);
    assert(places);

    driver->devices.bitfield = 0;

    for (device_driver_id_t device_driver_id = 0; device_driver_id < driver->devices.n ; ++device_driver_id)
    {
        assert(driver->f_device_cpuset);
        int err = driver->f_device_cpuset(runtime->topology, places + device_driver_id, device_driver_id);
        if (err)
        {
            LOGGER_WARN("Invalid cpuset returned for device %d - using default cpuset", device_driver_id);
            CPU_ZERO(places + device_driver_id);
            long nproc = sysconf(_SC_NPROCESSORS_CONF);
            for (int i = 0; i < nproc; ++i)
                CPU_SET(i, places + device_driver_id);
        }

        // set the device global id
        const device_unique_id_t device_unique_id = runtime->drivers.devices.n++;
        driver->devices.unique_ids[device_driver_id] = device_unique_id;
        driver->devices.bitfield |= (1 << device_unique_id);
    }

    // create the driver team
    driver->team.desc.args                = driver;
    driver->team.desc.binding.flags       = XKRT_TEAM_BINDING_FLAG_NONE;
    driver->team.desc.binding.mode        = XKRT_TEAM_BINDING_MODE_COMPACT;
    driver->team.desc.binding.nplaces     = driver->devices.n;
    driver->team.desc.binding.places      = XKRT_TEAM_BINDING_PLACES_EXPLICIT;
    driver->team.desc.binding.places_list = places;
    driver->team.desc.master_is_member    = false;
    driver->team.desc.nthreads            = driver->devices.n;
    driver->team.desc.routine             = (team_routine_t) driver_thread_main;

    // prepare a barrier, to synchronize devices of that driver
    if (pthread_barrier_init(&driver->barrier, NULL, driver->devices.n))
        LOGGER_FATAL("Couldnt initialized pthread_barrier_t");

    return 0;
}

/* Directories searched for driver plugins, in order */
static std::vector<std::string>
drivers_plugin_dirs(runtime_t * runtime)
{
    std::vector<std::string> dirs;

    // XKRT_DRIVERS_PATH
    if (const char * path = runtime->conf.drivers.path)
    {
        for (const char * p = path ; *p ; )
        {
            const char * colon = strchrnul(p, ':');
            if (colon > p)
                dirs.emplace_back(p, colon);
            p = (*colon) ? colon + 1 : colon;
        }
    }

    // next to libxkrt.so
    Dl_info info;
    if (dladdr((void *) &drivers_plugin_dirs, &info) && info.dli_fname)
    {
        std::string dir(info.dli_fname);
        const size_t slash = dir.rfind('/');
        dir = (slash == std::string::npos) ? "." : dir.substr(0, slash);
        dirs.push_back(dir + "/" + XKRT_DRIVERS_DIR);
    }

    return dirs;
}

/* Shared libraries of the directory, sorted by name */
static std::vector<std::string>
drivers_plugin_files(const std::string & dir)
{
    std::vector<std::string> files;

    DIR * d = opendir(dir.c_str());
    if (d == NULL)
        return files;

    while (struct dirent * entry = readdir(d))
    {
        const size_t len = strlen(entry->d_name);
        if (len > 3 && strcmp(entry->d_name + len - 3, ".so") == 0)
            files.push_back(dir + "/" + entry->d_name);
    }
    closedir(d);

    std::sort(files.begin(), files.end());
    return files;
}

/* Load the driver plugin at `path`, and register its driver */
static void
driver_load_plugin(
    runtime_t * runtime,
    const char * path,
    const device_unique_id_t ndevices_requested
) {
    LOGGER_INFO("Found driver plugin `%s`", path);

    void * handle = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (handle == NULL)
    {
        LOGGER_WARN("Could not load driver plugin `%s`: %s", path, dlerror());
        return ;
    }

    const driver_plugin_t * plugin = (const driver_plugin_t *) dlsym(handle, XKRT_DRIVER_PLUGIN_SYMBOL);
    if (plugin == NULL)
    {
        LOGGER_WARN("`%s` is not a driver plugin: no `%s` symbol", path, XKRT_DRIVER_PLUGIN_SYMBOL);
        dlclose(handle);
        return ;
    }

    if (plugin->abi_version          != XKRT_DRIVER_ABI_VERSION         ||
        plugin->sizeof_driver        != sizeof(driver_t)                ||
        plugin->sizeof_device        != sizeof(device_t)                ||
        plugin->sizeof_command_queue != sizeof(command_queue_t)         ||
        plugin->sizeof_command       != sizeof(command_t))
    {
        LOGGER_WARN("Driver plugin `%s` was compiled for another XKRT version or configuration - recompile it", path);
        dlclose(handle);
        return ;
    }

    const char * name = plugin->name;
    if (runtime->driver_get_by_name(name))
    {
        LOGGER_INFO("Driver `%s` already loaded, ignoring `%s`", name, path);
        dlclose(handle);
        return ;
    }

    if (runtime->conf.drivers.nthreads_per_device(name) == 0)
    {
        LOGGER_INFO("Driver `%s` is not in `XKRT_DRIVERS`, ignoring `%s`", name, path);
        dlclose(handle);
        return ;
    }

    driver_t * driver = plugin->create();
    if (driver == NULL || driver_register(runtime, driver, name, handle, ndevices_requested))
        dlclose(handle);
}

/* initialize drivers and create 1 thread per gpu starting on the passed routine */
void
drivers_init(runtime_t * runtime)
{
    // PARAMETERS
    device_unique_id_t ndevices_requested  = runtime->conf.device.ngpus + 1; // host device + ngpus
    assert(ndevices_requested < XKRT_DEVICES_MAX);

    // SET MEMBERS
    memset(runtime->drivers.list, 0, sizeof(runtime->drivers.list));
    memset(runtime->drivers.handles, 0, sizeof(runtime->drivers.handles));
    memset(runtime->drivers.devices.list, 0, sizeof(runtime->drivers.devices.list));
    runtime->drivers.n = 0;
    runtime->drivers.devices.n = 0;

    // TODO: currently sequentially initializing driver.
    // Maybe we should initialize them in parallel, but that'd break XKAAPI_NGPUS semantic

    ////////////////////////////////////////////////
    // First, load drivers and count their devices //
    ////////////////////////////////////////////////

    // the host driver is built-in, and always first: its device is the host device
    static_assert(XKRT_HOST_DRIVER_INDEX == 0);
    static_assert(XKRT_HOST_DEVICE_UNIQUE_ID == 0);
    extern driver_t * XKRT_DRIVER_HOST_create_driver(void);
    if (driver_register(runtime, XKRT_DRIVER_HOST_create_driver(), XKRT_HOST_DRIVER_NAME, NULL, ndevices_requested))
        LOGGER_FATAL("Could not load the host driver");

    // then, plugins, while devices are requested
    for (const std::string & dir : drivers_plugin_dirs(runtime))
    {
        LOGGER_INFO("Looking for driver plugins in `%s`", dir.c_str());
        for (const std::string & file : drivers_plugin_files(dir))
        {
            if (runtime->drivers.devices.n >= ndevices_requested)
                break ;
            if (runtime->drivers.n == XKRT_DRIVERS_MAX)
            {
                LOGGER_WARN("Loaded `XKRT_DRIVERS_MAX` = %d drivers, ignoring `%s`", XKRT_DRIVERS_MAX, file.c_str());
                break ;
            }
            driver_load_plugin(runtime, file.c_str(), ndevices_requested);
        }
    }
    assert(runtime->drivers.devices.n <= ndevices_requested);

    for (int i = 0 ; i < runtime->conf.drivers.n ; ++i)
        if (runtime->driver_get_by_name(runtime->conf.drivers.list[i].name) == NULL)
            LOGGER_WARN("Driver `%s` of `XKRT_DRIVERS` was not loaded", runtime->conf.drivers.list[i].name);

    // drivers with devices
    int ndrivers = 0;
    for (driver_index_t index = 0 ; index < runtime->drivers.n ; ++index)
        if (runtime->drivers.list[index]->devices.n)
            ++ndrivers;

    // prepare a barrier, to synchronize drivers
    if (pthread_barrier_init(&runtime->drivers.barrier, NULL, ndrivers + 1))
        LOGGER_FATAL("Couldnt initialized pthread_barrier_t");

    ////////////////////////////////////////////////
    // Second, init device of each driver         //
    ////////////////////////////////////////////////

    // for each driver with devices, create a team of thread
    for (driver_index_t index = 0 ; index < runtime->drivers.n ; ++index)
    {
        driver_t * driver = runtime->drivers.list[index];
        if (driver->devices.n)
            runtime->team_create(&driver->team);
    }

    // wait for all devices to be created
    pthread_barrier_wait(&runtime->drivers.barrier);

    // DEBUG OUTPUT
    if (runtime->drivers.devices.n == 0)
        LOGGER_WARN("No devices found :-(");
    else
        LOGGER_INFO("Found %d devices (with %d requested)", runtime->drivers.devices.n, ndevices_requested);
}

void
drivers_deinit(runtime_t * runtime)
{
    // notify each thread to stop
    for (device_unique_id_t device_unique_id = 0 ; device_unique_id < runtime->drivers.devices.n ; ++device_unique_id)
    {
        device_t * device = runtime->drivers.devices.list[device_unique_id];
        assert(device);
        device->state = XKRT_DEVICE_STATE_STOP;
        device->team->wakeup();
    }

    // finalize each driver
    for (driver_index_t index = 0 ; index < runtime->drivers.n ; ++index)
    {
        // join threads
        driver_t * driver = runtime->drivers.list[index];
        assert(driver);
        if (driver->devices.n)
        {
            runtime->team_join(&driver->team);
            free(driver->team.desc.binding.places_list);
        }

        // finalize driver
        if (driver->f_finalize)
            driver->f_finalize();
        else
            LOGGER_WARN("Driver `%s` is missing `f_finalize`", driver->get_name());

        // the plugin stays mapped (RTLD_NODELETE): its code may still be referenced (atexit handlers...)
        if (runtime->drivers.handles[index])
            dlclose(runtime->drivers.handles[index]);
        runtime->drivers.list[index] = NULL;
        runtime->drivers.handles[index] = NULL;
    }
    runtime->drivers.n = 0;
}

device_t *
driver_device_get(driver_t * driver, device_driver_id_t device_driver_id)
{
    assert(device_driver_id >= 0);
    assert(device_driver_id < driver->devices.n);
    return driver->devices.list[device_driver_id];
}

/////////////////////////////////
// DEVICE AND QUEUE MANAGEMENT //
/////////////////////////////////

void
driver_t::device_offloader_init(device_t * device)
{
    assert(device->driver_index == this->index);

    /* next thread to use (round robin) */
    device->next_thread = 0;

    /* each thread allocates its own storage (device_offloader_init_thread) */
    memset(device->tls, 0, sizeof(device->tls));

    /* count total number of queue */
    device->nqueues_per_thread = 0;

    for (int qtype = 0 ; qtype < XKRT_QUEUE_TYPE_ALL ; ++qtype)
    {
        device->count[qtype] = (device->conf->offloader.queues[qtype].n >= 0) ? device->conf->offloader.queues[qtype].n : this->f_command_queue_suggest ? this->f_command_queue_suggest(device->driver_id, (command_queue_type_t) qtype) : 4;
        device->nqueues_per_thread += device->count[qtype];
    }
}

void
driver_t::device_offloader_init_thread(
    device_t * device,
    int tid
) {
    assert(device->driver_index == this->index);
    assert(tid >= 0 && tid < XKRT_MAX_THREADS_PER_DEVICE);
    assert(device->tls[tid] == NULL);

    /* the thread's storage, in one block of whole cache lines: the
     * device_tls_t, then its queues. Allocated and first touched by the
     * thread itself, so it lands on its NUMA node. */
    const size_t n = (size_t) device->nqueues_per_thread;
    const size_t L = hardware_destructive_interference_size;
    size_t size = sizeof(device_tls_t) + n * sizeof(command_queue_t *);
    size = (size + L - 1) / L * L;
    void * block = NULL;
    if (posix_memalign(&block, L, size))
        LOGGER_FATAL("Could not allocate the storage of a device thread");
    memset(block, 0, size);

    device_tls_t * tls = (device_tls_t *) block;
    for (int qtype = 0 ; qtype < XKRT_QUEUE_TYPE_ALL ; ++qtype)
        new (&tls->next_queue[qtype]) std::atomic<int>(0);
    command_queue_t ** all_queues = (command_queue_t **) (tls + 1);

    /* retrieve queue offset per type */
    uint16_t i = 0;
    for (int qtype = 0 ; qtype < XKRT_QUEUE_TYPE_ALL ; ++qtype)
    {
        tls->queues[qtype] = all_queues + i;
        for (int j = 0 ; j < device->count[qtype] ; ++j, ++i)
        {
            // create a new queue
            all_queues[i] = this->f_command_queue_create(device, static_cast<command_queue_type_t>(qtype), device->conf->offloader.capacity);
            if (all_queues[i] == NULL)
            {
                device->count[qtype] = j;
                break ;
            }
        }
    }
    assert(i <= device->nqueues_per_thread);
    tls->all_queues = all_queues;
    tls->nqueues    = i;

    /* published to the other threads by the device's init barrier */
    device->tls[tid] = tls;
}

void
driver_t::device_offloader_deinit_thread(
    device_t * device,
    int tid
) {
    assert(device->driver_index == this->index);
    device_tls_t * tls = device->tls[tid];
    if (tls == NULL)
        return ;

    if (this->f_command_queue_delete)
        for (int i = 0 ; i < tls->nqueues ; ++i)
            this->f_command_queue_delete(device, tls->all_queues[i]);

    device->tls[tid] = NULL;
    free(tls);
}

/** launch the head of the queue: its oldest committed, non-yet-launched
 * command, if any. Return 1 if it is now pending completion, else 0 */
static inline int
driver_device_command_queue_launch_head(
    driver_t * driver,
    device_t * device,
    command_queue_t * queue
) {
    assert(driver->index == device->driver_index);

    int r = 0;
    xkrt_command_queue_list_counter_t p;
    command_t * cmd;
    if ((cmd = queue->ready_peek(&p)) != NULL)
    {
        LOGGER_DEBUG(
            "Decoding command `%s` on queue %p of type `%s` - slot=%u",
            cgir::command_type_to_str(cmd->type),
            queue,
            command_queue_type_to_str(queue->type),
            p
        );

        /* launch command */
        switch (cmd->type)
        {
            /* Empty commands need not to execute anything */
            case (cgir::COMMAND_TYPE_COPY_H2H_1D):
            case (cgir::COMMAND_TYPE_COPY_H2H_2D):
            {
                LOGGER_FATAL("Not implemented");
                break ;
            }

            /******************************/
            /* launch commands via driver */
            /******************************/

            case (cgir::COMMAND_TYPE_PROG):
            {
                /* If it is a program launcher, just execute the user routine
                 * on the device's host thread */
                if (cmd->flags & COMMAND_FLAG_PROG_LAUNCHER)
                {
                    prog_launcher_t launch = (prog_launcher_t) cmd->prog.launcher.fixed.fn;
                    runtime_t * runtime = (runtime_t *) cmd->prog.launcher.fixed.args[0];
                    task_t * task = (task_t *) cmd->prog.launcher.fixed.args[1];
                    launch(runtime, device, task, queue, cmd, p);
                    break ;
                }
                /* otherwise the driver launches the program via its variadic
                 * launcher, or via a JIT-compiled version */
                const bool driver_will_load =
                    cmd->prog.source.type == cgir::COMMAND_PROG_SOURCE_TYPE_PTX &&
                    cmd->prog.source.content.llvmir.raw != NULL;
                if (cmd->prog.launcher.variadic.fn == NULL && !driver_will_load)
                    LOGGER_FATAL("PROG command has a NULL function pointer. Did you forget to JIT?");
                /* else, fallthrough so the driver launch the program */
            }

            case (cgir::COMMAND_TYPE_PACK):
            case (cgir::COMMAND_TYPE_COPY_H2D_1D):
            case (cgir::COMMAND_TYPE_COPY_D2H_1D):
            case (cgir::COMMAND_TYPE_COPY_D2D_1D):
            case (cgir::COMMAND_TYPE_COPY_H2D_2D):
            case (cgir::COMMAND_TYPE_COPY_D2H_2D):
            case (cgir::COMMAND_TYPE_COPY_D2D_2D):
            case (cgir::COMMAND_TYPE_FD_READ):
            case (cgir::COMMAND_TYPE_FD_WRITE):
            default:
            {
                /* some successor waits on it on the device (command_t::order) */
                if (cmd->order.launched.func)
                    cmd->order_launched(&queue->entries[p]);

                int err = driver->f_command_queue_launch(device->driver_id, queue, cmd, p);
                switch (err)
                {
                    case (0):
                    case (EINPROGRESS):
                    {
                        /* successors ordered on the device can go now */
                        if (cmd->order.launched.func)
                            cmd->order.launched.raise();
                        break ;
                    }

                    case (ENOSYS):
                    {
                        LOGGER_FATAL("Command `%s` not implemented", cgir::command_type_to_str(cmd->type));
                        break ;
                    }

                    default:
                    {
                        LOGGER_FATAL("Unknown error after decoding command");
                        break ;
                    }
                }
            }
        }

        /* if the command is synchronous, it is completed now. */
        if (cmd->flags & COMMAND_FLAG_SYNCHRONOUS)
        {
            cmd->completion_callback_raise();
            if (cmd->flags & COMMAND_FLAG_POOLED)
            {
                tuning::forget(cmd);
                queue->pool.free(cmd);
            }
            queue->ready_commit_synchronous();
        }
        /* else, keep it in the pending region [r, s) (same slot, no copy) */
        else
        {
            queue->ready_commit_pending();
            ++r;
        }
    }

    LOGGER_DEBUG("has_ready = %d, pending_empty = %d",
            queue->has_ready(), queue->pending_empty());

    return r;
}

int
driver_t::device_offloader_launch(
    device_t * device,
    int tid,
    const command_queue_type_t qtype
) {
    int r = 0;

    /* Launch order: first the head of the queue of highest priority -- the
     * highest command_t::priority (cgir `critical-path` pass: the longest
     * chain behind the command) committed to it since the last call -- then
     * round-robin over the queues from the first, one command of each per
     * round, until none has a ready command.
     *
     * Commands are assigned to the queues round-robin too
     * (device_t::offloader_queue_next), so launching in queue order launches
     * them about in submission order: for a device-ordered replay, where a
     * launch releases successors, about breadth-first. Reordering the
     * queues, or draining one, would launch deep commands before shallower
     * ones they wait for, on in-order streams, blocking the commands queued
     * behind them. */
    device_tls_t * tls = device->tls[tid];
    assert(tls);
    const bool all = (qtype == XKRT_QUEUE_TYPE_ALL);
    command_queue_t ** queues = all ? tls->all_queues : tls->queues[qtype];
    const int n               = all ? tls->nqueues    : device->count[qtype];

    int first = 0;
    uint64_t first_priority = 0;
    for (int k = 0 ; k < n ; ++k)
    {
        std::atomic<uint64_t> & priority = queues[k]->priority;
        if (priority.load(std::memory_order_relaxed) == 0)
            continue ;
        const uint64_t p = priority.exchange(0, std::memory_order_relaxed);
        if (p > first_priority)
        {
            first = k;
            first_priority = p;
        }
    }

    if (first_priority)
        r += driver_device_command_queue_launch_head(this, device, queues[first]);

    for (bool any = true ; any ; )
    {
        any = false;
        for (int k = 0 ; k < n ; ++k)
        {
            command_queue_t * queue = queues[k];
            if (!queue->has_ready())
                continue ;
            r += driver_device_command_queue_launch_head(this, device, queue);
            any = true;
        }
    }

    return r;
}

template <bool blocking>
int
driver_t::device_offloader_progress(
    device_t * device,
    int tid,
    const command_queue_type_t qtype
) {
    int err = 0;
    unsigned int bgn = (qtype == XKRT_QUEUE_TYPE_ALL) ?                   0 : qtype;
    unsigned int end = (qtype == XKRT_QUEUE_TYPE_ALL) ? XKRT_QUEUE_TYPE_ALL : qtype + 1;
    for (unsigned int s = bgn ; s < end ; ++s)
    {
        for (int i = 0 ; i < device->count[s] ; ++i)
        {
            command_queue_t * queue = device->tls[tid]->queues[s][i];
            assert(queue);

            if (queue->pending_empty())
                continue ;

            xkrt_command_queue_list_counter_t n;
            do {
                if (blocking)
                {
                    this->device_command_queue_pending_wait(device, queue);
                    err = 0;
                }
                else
                    err = this->device_command_queue_pending_progress(device, queue);
                n = queue->pending_size();
                assert(n <= queue->capacity);
            } while (n > device->conf->offloader.queues[s].concurrency);
            assert(err == 0 || err == EINPROGRESS);
        }
    }
    return 0;
}

template int driver_t::device_offloader_progress<false>(device_t * device, int tid, const command_queue_type_t qtype);
template int driver_t::device_offloader_progress<true> (device_t * device, int tid, const command_queue_type_t qtype);

int
driver_t::device_offloader_wait_random_command(
    device_t * device,
    int tid
) {
    static thread_local unsigned int seed = 0x42;

    // randomly pick a type and a queue
    static_assert(XKRT_QUEUE_TYPE_ALL > 0);
    unsigned int rtype  = rand_r(&seed);
    unsigned int rqueue = rand_r(&seed);
    for (unsigned int ctype = 0 ; ctype < XKRT_QUEUE_TYPE_ALL ; ++ctype)
    {
        unsigned int s = (rtype + ctype) % XKRT_QUEUE_TYPE_ALL;

        command_queue_t * queue = NULL;
        for (int iqueue = 0 ; iqueue < device->count[s] ; ++iqueue)
        {
            unsigned int i = (rqueue + iqueue) % device->count[s];

            queue = device->tls[tid]->queues[s][i];
            assert(queue);

            // if the queue has pending commands
            if (!queue->pending_empty())
            {
                const xkrt_command_queue_list_counter_t slot = queue->pending_first();
                assert(slot < queue->capacity);

                command_t * cmd = queue->command_at(slot);
                assert(cmd);

                assert(this->f_command_queue_wait);

                // waiting on the first event of the randomly elected queue
                int err = this->f_command_queue_wait(queue, cmd, slot);

                // calling this to complete events and move queues pointers
                // but also detect out-of-order completions
                this->device_offloader_progress(device, tid);

                return err;
            }
        }
    }
    return 0;
}

//////////////////////
// QUEUE MANAGEMENT //
//////////////////////

int
driver_t::device_command_queue_pending_wait(
    device_t * device,
    command_queue_t * queue
) {
    assert(device->driver_index == this->index);
    if (!queue->pending_empty())
    {
        assert(this->f_command_queue_wait_all);
        this->f_command_queue_wait_all(queue);
        queue->complete_commands();
    }
    return 0;
}

int
driver_t::device_command_queue_pending_progress(
    device_t * device,
    command_queue_t * queue
) {
    assert(device->driver_index == this->index);
    if (queue->pending_empty())
        return 0;

    LOGGER_DEBUG("Progressing pending commands of queue %p of type `%s` (%d pending)",
            queue, command_queue_type_to_str(queue->type), queue->pending_size());
    // ask for progression of the given commands
    assert(this->f_command_queue_progress);
    const int r = this->f_command_queue_progress(queue);

    // reclaim the completed prefix, releasing slots back to producers
    queue->reclaim();

    LOGGER_DEBUG("Progressed pending commands of queue %p of type `%s` (%d pending)",
            queue, command_queue_type_to_str(queue->type), queue->pending_size());

    // return err code
    return r;
}


XKRT_NAMESPACE_END;
