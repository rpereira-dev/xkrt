/*
** Copyright 2024,2025 INRIA
**
** Contributors :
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

// TODO: reorganize all this, to avoid globals. Should be in some structure of runtime_t

/* See tuning.hpp. */

# include <xkrt/driver/tuning.hpp>

# include <xkrt/logger/logger.h>
# include <xkrt/sync/spinlock.h>
# include <cgir/command-graph.hpp>

# include <algorithm>
# include <atomic>
# include <cstring>
# include <limits>
# include <map>
# include <utility>
# include <vector>

XKRT_NAMESPACE_USE;
using namespace XKRT_NAMESPACE::tuning;

# if XKRT_SUPPORT_AUTOTUNING

/* pooled measurements of one choice */
typedef struct  pool_t
{
    choice_kind_t kind;

    /* number of candidates */
    unsigned int n;

    /* per candidate, warm-up excluded */
    std::vector<std::vector<double>> seconds;

    /* warm-up launch seen, per candidate */
    std::vector<bool> warm;

    /* commands sharing the pool */
    unsigned int ncmds;

    /* the decided candidate, or UNDECIDED */
    int decision;

    /* for logging */
    std::string name;
    std::vector<std::string> labels;

    pool_t(void) :
        kind(CHOICE_VARIANT),
        n(0),
        seconds(),
        warm(),
        ncmds(0),
        decision(UNDECIDED),
        name("?"),
        labels()
    {}

}               pool_t;

/* a command measuring a choice, until it adopts the decision. Held by the
 * command (command_t::tuning.member[kind]). */
typedef struct  member_t
{
    pool_t * pool;

    /* alternation counter */
    unsigned int launches;

    /* per-command state the caller needs back until the decision */
    std::vector<unsigned char> saved;

}               member_t;

/* protects every container below */
static spinlock_t lock = SPINLOCK_INITIALIZER;
static std::map<std::pair<choice_kind_t, pool_key_t>, pool_t> pools;
static std::atomic<unsigned int> nsamples(3);
static std::atomic<bool>         report(false);

static const char *
kind_name(choice_kind_t kind)
{
    switch (kind)
    {
        case (CHOICE_VARIANT): return "variant";
        case (CHOICE_GRID):    return "blocks";
    }
    return "?";
}

static double
best(const std::vector<double> & v)
{
    return *std::min_element(v.begin(), v.end());
}

/* Decide `p` if every candidate has enough samples. Lock held. */
static void
try_decide_locked(pool_t * p)
{
    if (p->decision != UNDECIDED)
        return ;
    const unsigned int s = nsamples.load(std::memory_order_relaxed);
    for (unsigned int k = 0 ; k < p->n ; ++k)
        if (p->seconds[k].size() < s)
            return ;
    int b = 0;
    for (unsigned int k = 1 ; k < p->n ; ++k)
        if (best(p->seconds[k]) < best(p->seconds[b]))
            b = (int) k;
    p->decision = b;

    std::string line;
    for (unsigned int k = 0 ; k < p->n ; ++k)
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s%s:%.1fus", k ? " " : "", p->labels[k].c_str(),
                 1e6 * best(p->seconds[k]));
        line += buf;
    }
    LOGGER_INFO("prog `%s`: %s %s (best of %u launches each): keeping %s",
                p->name.c_str(), kind_name(p->kind), line.c_str(), s, p->labels[b].c_str());

    /* XKRT_PROG_TUNING_REPORT: asked for explicitly, so not through the logger
     * (compiled out of release builds), but to its stream */
    if (report.load(std::memory_order_relaxed))
    {
        fprintf(LOGGER_FD, "XKRT tuning: %s prog `%s` commands=%u %s kept=%s\n",
                kind_name(p->kind), p->name.c_str(), p->ncmds, line.c_str(), p->labels[b].c_str());
        fflush(LOGGER_FD);
    }
}

static void
copy_out(const member_t & m, void * saved, size_t saved_size)
{
    if (saved && saved_size && m.saved.size() == saved_size)
        memcpy(saved, m.saved.data(), saved_size);
}

/* the command's membership slot for `kind`. Lock held. */
static inline member_t *&
member_slot(const command_t * command, choice_kind_t kind)
{
    return reinterpret_cast<member_t *&>(const_cast<command_t *>(command)->tuning.member[kind]);
}

/* forget the command's membership for `kind`. Lock held. */
static inline void
member_forget(member_t *& m)
{
    delete m;
    m = NULL;
}

# endif /* XKRT_SUPPORT_AUTOTUNING */

cgir::command_prog_variant_t
XKRT_NAMESPACE::tuning::variant_of(int candidate)
{
    switch (candidate)
    {
        case (VARIANT_CANDIDATE_JIT): return cgir::CGIR_COMMAND_PROG_VARIANT_JIT;
        case (VARIANT_CANDIDATE_AOT): return cgir::CGIR_COMMAND_PROG_VARIANT_AOT;
        default:                      return cgir::CGIR_COMMAND_PROG_VARIANT_UNDECIDED;
    }
}

# if XKRT_SUPPORT_AUTOTUNING

void
XKRT_NAMESPACE::tuning::configure(unsigned int samples, bool report_decisions)
{
    nsamples.store(samples, std::memory_order_relaxed);
    report.store(report_decisions, std::memory_order_relaxed);
}

unsigned int
XKRT_NAMESPACE::tuning::samples(void)
{
    return nsamples.load(std::memory_order_relaxed);
}

int
XKRT_NAMESPACE::tuning::choose(
    choice_kind_t kind,
    const command_t * command,
    const pool_key_t & key,
    unsigned int n,
    const char * name,
    const std::function<std::string(unsigned int)> & label,
    void * saved,
    size_t saved_size,
    sink_t * trial
) {
    *trial = sink_t();
    int k;

    SPINLOCK_LOCK(lock);
    {
        member_t *& slot = member_slot(command, kind);
        if (slot == NULL)
        {
            pool_t & p = pools[std::make_pair(kind, key)];
            if (p.n == 0)
            {
                p.kind = kind;
                p.n    = n;
                p.seconds.assign(n, std::vector<double>());
                p.warm.assign(n, false);
                for (unsigned int c = 0 ; c < n ; ++c)
                    p.labels.push_back(label(c));
                if (name)
                    p.name = name;
                if (nsamples.load(std::memory_order_relaxed) == 0)
                    p.decision = 0;
            }
            slot = new member_t();
            slot->pool     = &p;
            slot->launches = p.ncmds++;   /* stagger the first candidate across the pool */
            if (saved && saved_size)
                slot->saved.assign((unsigned char *) saved, (unsigned char *) saved + saved_size);
        }

        member_t & m = *slot;
        copy_out(m, saved, saved_size);
        pool_t * p = m.pool;
        if (p->decision != UNDECIDED)
        {
            k = p->decision;
            member_forget(slot);
        }
        else
        {
            k = (int) (m.launches++ % p->n);
            trial->pool      = p;
            trial->candidate = k;
        }
    }
    SPINLOCK_UNLOCK(lock);

    return k;
}

int
XKRT_NAMESPACE::tuning::settle(choice_kind_t kind, const command_t * command, int fallback,
                               void * saved, size_t saved_size)
{
    int d = UNDECIDED;

    SPINLOCK_LOCK(lock);
    {
        member_t *& slot = member_slot(command, kind);
        if (slot)
        {
            copy_out(*slot, saved, saved_size);
            d = slot->pool->decision;
            member_forget(slot);
        }
    }
    SPINLOCK_UNLOCK(lock);

    return (d != UNDECIDED) ? d : fallback;
}

bool
XKRT_NAMESPACE::tuning::decided(choice_kind_t kind, const command_t * command)
{
    bool r;

    SPINLOCK_LOCK(lock);
    {
        const member_t * m = member_slot(command, kind);
        r = (m && m->pool->decision != UNDECIDED);
    }
    SPINLOCK_UNLOCK(lock);

    return r;
}

void
XKRT_NAMESPACE::tuning::measure_into(command_t * command, command_t * into)
{
    /* before the command is committed: its launch, on the device thread, is
     * ordered after this by the queue */
    command->tuning.into = into;
    command->flags = (command_flag_t) (command->flags | COMMAND_FLAG_MEASURE);
}

bool
XKRT_NAMESPACE::tuning::measure(const command_t * command, sink_t * trial)
{
    if ((command->flags & COMMAND_FLAG_MEASURE) && command->tuning.into)
    {
        /* one launch: the record takes its duration once */
        trial->into = command->tuning.into;
        const_cast<command_t *>(command)->tuning.into = NULL;
    }
    return !trial->empty();
}

void
XKRT_NAMESPACE::tuning::record(const sink_t & s, double seconds)
{
    SPINLOCK_LOCK(lock);
    if (s.pool)
    {
        pool_t * p = (pool_t *) s.pool;
        if (!p->warm[s.candidate])
            p->warm[s.candidate] = true;
        else
            p->seconds[s.candidate].push_back(seconds);
        try_decide_locked(p);
    }
    if (s.into)
        s.into->duration = (uint64_t) std::max(1.0, 1e9 * seconds);
    SPINLOCK_UNLOCK(lock);
}

void
XKRT_NAMESPACE::tuning::forget_members(command_t * command)
{
    SPINLOCK_LOCK(lock);
    for (int k = 0 ; k < XKRT_TUNING_CHOICES ; ++k)
        member_forget(member_slot(command, (choice_kind_t) k));
    SPINLOCK_UNLOCK(lock);
}

# endif /* XKRT_SUPPORT_AUTOTUNING */
