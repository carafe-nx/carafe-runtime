#include "orchestrator_state.h"

enum {
    DOMINANT_CORE_PERMILLE = 850,
    HEAVY_THREAD_PERMILLE = 300,
    SYSTEM_VISITOR_MINIMUM_PERMILLE = 150,
    ASSUMED_SYSTEM_LOAD_PERMILLE = 350,
    RELEASE_CORE_PERMILLE = 600,
    MINIMUM_GAIN_PERMILLE = 50,
    STAY_MARGIN_PERMILLE = 30,
    PEAK_FADE_DIVISOR = 16,
    PLACEMENT_ENTRY_PERIODS = 2,
    PLACEMENT_CHANGE_PERIODS = 2,
    PLACEMENT_RELEASE_PERIODS = 3
};

typedef struct PolicyThread {
    uint32_t demand;
    uint32_t proposed_mask;
    size_t client_index;
    bool movable;
} PolicyThread;

typedef struct PolicyWork {
    PolicyThread threads[ORCHESTRATOR_MAX_THREADS];
    size_t order[ORCHESTRATOR_MAX_THREADS];
    size_t ordered_count;
    uint32_t current_load[ORCHESTRATOR_CORE_COUNT];
    uint32_t planned_load[ORCHESTRATOR_CORE_COUNT];
} PolicyWork;

static uint32_t core_bit(uint32_t core)
{
    return UINT32_C(1) << core;
}

uint32_t orchestrator_first_core(uint32_t mask)
{
    for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; core++) {
        if ((mask & core_bit(core)) != 0) {
            return core;
        }
    }
    return ORCHESTRATOR_CORE_COUNT;
}

static bool is_single_core(uint32_t mask)
{
    return mask != 0 && (mask & (mask - 1)) == 0;
}

static uint32_t demand_of(const OrchestratorTrackedThread *thread)
{
    return thread->stalled ? 0 : thread->load_permille;
}

static size_t find_movable_client(const Orchestrator *orchestrator, const OrchestratorTrackedThread *server)
{
    if (server->registration.affinity_fixed || server->registration.client_thread_id == 0) {
        return ORCHESTRATOR_MAX_THREADS;
    }
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        const OrchestratorTrackedThread *client_thread = &orchestrator->threads[index];
        const OrchestratorThreadRegistration *client = &client_thread->registration;
        if (client->thread_id == server->registration.client_thread_id && !client->affinity_fixed &&
            !client_thread->pipeline_home_mask &&
            (client->allowed_core_mask & ~server->registration.allowed_core_mask) == 0) {
            return index;
        }
    }
    return ORCHESTRATOR_MAX_THREADS;
}

static void spread_load(uint32_t *loads, uint32_t mask, uint32_t demand)
{
    uint32_t core_count = 0;
    for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; core++) {
        core_count += (mask & core_bit(core)) != 0 ? 1u : 0u;
    }
    for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; core++) {
        if ((mask & core_bit(core)) != 0) {
            loads[core] += demand / core_count;
        }
    }
}

static void measure_load(const Orchestrator *orchestrator, const OrchestratorCoreSample *sample, PolicyWork *work)
{
    uint32_t movable_load[ORCHESTRATOR_CORE_COUNT] = {0};
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        const OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        PolicyThread *entry = &work->threads[index];
        bool server = thread->registration.role == ORCHESTRATOR_SERVER_CONNECTION;
        entry->movable = !server && !thread->registration.affinity_fixed && !thread->pipeline_home_mask;
        entry->client_index = server ? find_movable_client(orchestrator, thread) : ORCHESTRATOR_MAX_THREADS;
        uint32_t demand = demand_of(thread);
        size_t owner = entry->client_index < ORCHESTRATOR_MAX_THREADS ? entry->client_index : index;
        work->threads[owner].demand += demand;
        bool moves = entry->movable || owner != index;
        spread_load(moves ? movable_load : work->planned_load, thread->current_core_mask, demand);
    }
    for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; core++) {
        if ((orchestrator->available_core_mask & core_bit(core)) == 0) {
            continue;
        }
        if (sample != NULL) {
            uint32_t measured = sample->busy_permille[core];
            work->current_load[core] = measured;
            work->planned_load[core] = measured > movable_load[core] ? measured - movable_load[core] : 0;
        } else {
            if (core_bit(core) == ORCHESTRATOR_SYSTEM_CORE) {
                work->planned_load[core] += ASSUMED_SYSTEM_LOAD_PERMILLE;
            }
            work->current_load[core] = work->planned_load[core] + movable_load[core];
        }
    }
}

static bool precedes(const Orchestrator *orchestrator, const PolicyWork *work, size_t first, size_t second)
{
    uint32_t first_demand = work->threads[first].demand;
    uint32_t second_demand = work->threads[second].demand;
    if (first_demand != second_demand) {
        return first_demand > second_demand;
    }
    return orchestrator->threads[first].registration.thread_id < orchestrator->threads[second].registration.thread_id;
}

static void order_movable_threads(const Orchestrator *orchestrator, PolicyWork *work, OrchestratorPlan *plan)
{
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        const OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        plan->desired_core_masks[index] = thread->desired_core_mask;
        uint32_t peak = thread->peak_permille - thread->peak_permille / PEAK_FADE_DIVISOR;
        uint32_t demand = work->threads[index].demand;
        plan->peaks_permille[index] = demand > peak ? demand : peak;
        if (!work->threads[index].movable) {
            continue;
        }
        size_t position = work->ordered_count++;
        while (position > 0 && precedes(orchestrator, work, index, work->order[position - 1])) {
            work->order[position] = work->order[position - 1];
            position--;
        }
        work->order[position] = index;
    }
}

static bool can_visit_system(const OrchestratorTrackedThread *thread, uint32_t demand, uint32_t peak)
{
    return thread->registration.role == ORCHESTRATOR_GUEST_WORKER &&
           demand >= SYSTEM_VISITOR_MINIMUM_PERMILLE && demand < HEAVY_THREAD_PERMILLE &&
           peak < HEAVY_THREAD_PERMILLE;
}

static uint32_t eligible_cores(const OrchestratorTrackedThread *thread, uint32_t demand,
                               uint32_t peak, bool heaviest, uint32_t main_core_mask)
{
    uint32_t allowed = thread->registration.allowed_core_mask;
    uint32_t application_cores = allowed & ORCHESTRATOR_APPLICATION_CORES;
    bool compiler = thread->registration.role == ORCHESTRATOR_DXVK_COMPILER ||
                    thread->registration.role == ORCHESTRATOR_MESA_COMPILER;
    if (compiler && (application_cores & ~main_core_mask) != 0) {
        application_cores &= ~main_core_mask;
    }
    bool may_use_system = orchestrator_prefers_system_core(thread->registration.role) ||
                          can_visit_system(thread, demand, peak);
    if ((!heaviest && may_use_system) || application_cores == 0) {
        application_cores |= allowed & ORCHESTRATOR_SYSTEM_CORE;
    }
    return application_cores;
}

static uint32_t choose_core(uint32_t candidates, const uint32_t *loads, uint32_t current_mask)
{
    uint32_t best = orchestrator_first_core(candidates);
    for (uint32_t core = best + 1; core < ORCHESTRATOR_CORE_COUNT; core++) {
        if ((candidates & core_bit(core)) != 0 && loads[core] < loads[best]) {
            best = core;
        }
    }
    if (is_single_core(current_mask) && (current_mask & candidates) != 0 &&
        loads[orchestrator_first_core(current_mask)] <= loads[best] + STAY_MARGIN_PERMILLE) {
        return orchestrator_first_core(current_mask);
    }
    return best;
}

static size_t find_main_thread(const Orchestrator *orchestrator)
{
    size_t main_index = ORCHESTRATOR_MAX_THREADS;
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        const OrchestratorThreadRegistration *registration = &orchestrator->threads[index].registration;
        if (registration->role == ORCHESTRATOR_GAME_MAIN &&
            (main_index == ORCHESTRATOR_MAX_THREADS ||
             registration->thread_id < orchestrator->threads[main_index].registration.thread_id)) {
            main_index = index;
        }
    }
    return main_index;
}

static void propose_layout(const Orchestrator *orchestrator, const OrchestratorPlan *plan, PolicyWork *work)
{
    size_t main_index = find_main_thread(orchestrator);
    uint32_t main_mask = main_index == ORCHESTRATOR_MAX_THREADS ? 0 :
                         orchestrator->threads[main_index].current_core_mask & ORCHESTRATOR_APPLICATION_CORES;
    for (size_t position = 0; position < work->ordered_count; position++) {
        size_t index = work->order[position];
        const OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        PolicyThread *entry = &work->threads[index];
        uint32_t candidates = eligible_cores(thread, entry->demand, plan->peaks_permille[index],
                                             position == 0, main_mask);
        uint32_t core = choose_core(candidates, work->planned_load, thread->current_core_mask);
        entry->proposed_mask = core_bit(core);
        work->planned_load[core] += entry->demand;
        if (index == main_index) {
            main_mask = entry->proposed_mask;
        }
    }
}

static uint32_t busiest_core(const uint32_t *loads)
{
    uint32_t busiest = 0;
    for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; core++) {
        if (loads[core] > busiest) {
            busiest = loads[core];
        }
    }
    return busiest;
}

static bool changes_placement(const Orchestrator *orchestrator, const PolicyWork *work)
{
    for (size_t position = 0; position < work->ordered_count; position++) {
        size_t index = work->order[position];
        const OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        uint32_t proposed = work->threads[index].proposed_mask;
        if (proposed != thread->current_core_mask || proposed != thread->desired_core_mask) {
            return true;
        }
    }
    return false;
}

static bool needs_system_return(const Orchestrator *orchestrator, const PolicyWork *work,
                                const OrchestratorPlan *plan)
{
    for (size_t position = 0; position < work->ordered_count; position++) {
        size_t index = work->order[position];
        const OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        if (orchestrator_home_mask(thread) == ORCHESTRATOR_SYSTEM_CORE) {
            continue;
        }
        bool visiting = thread->current_core_mask == ORCHESTRATOR_SYSTEM_CORE;
        uint32_t demand = work->threads[index].demand;
        if (visiting && demand >= HEAVY_THREAD_PERMILLE) {
            return true;
        }
        if (!visiting && thread->desired_core_mask == ORCHESTRATOR_SYSTEM_CORE &&
            !can_visit_system(thread, demand, plan->peaks_permille[index])) {
            return true;
        }
    }
    return false;
}

static void adopt_layout(const PolicyWork *work, OrchestratorPlan *plan)
{
    for (size_t position = 0; position < work->ordered_count; position++) {
        size_t index = work->order[position];
        plan->desired_core_masks[index] = work->threads[index].proposed_mask;
    }
}

static void release_placement(const Orchestrator *orchestrator, const PolicyWork *work, OrchestratorPlan *plan)
{
    for (size_t position = 0; position < work->ordered_count; position++) {
        size_t index = work->order[position];
        const OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        uint32_t home = orchestrator_home_mask(thread);
        bool home_is_system = home == ORCHESTRATOR_SYSTEM_CORE;
        bool on_system = thread->current_core_mask == ORCHESTRATOR_SYSTEM_CORE;
        bool planned_for_system = plan->desired_core_masks[index] == ORCHESTRATOR_SYSTEM_CORE;
        plan->desired_core_masks[index] = on_system != home_is_system || planned_for_system != home_is_system
                                             ? home : thread->current_core_mask;
    }
    plan->policy = (OrchestratorPolicyState){0};
}

static void seat_new_threads(const Orchestrator *orchestrator, PolicyWork *work, OrchestratorPlan *plan)
{
    for (size_t position = 0; position < work->ordered_count; position++) {
        size_t index = work->order[position];
        const OrchestratorTrackedThread *thread = &orchestrator->threads[index];
        uint32_t candidates = plan->desired_core_masks[index] & ORCHESTRATOR_APPLICATION_CORES;
        if (candidates == 0 || is_single_core(plan->desired_core_masks[index]) || thread->stalled) {
            continue;
        }
        uint32_t core = choose_core(candidates, work->current_load, 0);
        plan->desired_core_masks[index] = core_bit(core);
        work->current_load[core] += work->threads[index].demand;
    }
}

static void update_placement(const Orchestrator *orchestrator, PolicyWork *work, OrchestratorPlan *plan)
{
    OrchestratorPolicyState *policy = &plan->policy;
    uint32_t busiest = plan->result.busiest_core_permille;
    uint32_t planned = plan->result.planned_core_permille;
    bool changes = changes_placement(orchestrator, work);
    bool better = changes && busiest >= DOMINANT_CORE_PERMILLE && planned + MINIMUM_GAIN_PERMILLE <= busiest;
    if (policy->mode == ORCHESTRATOR_WATCHING) {
        policy->busy_periods = better ? policy->busy_periods + 1 : 0;
        if (policy->busy_periods >= PLACEMENT_ENTRY_PERIODS) {
            adopt_layout(work, plan);
            *policy = (OrchestratorPolicyState){.mode = ORCHESTRATOR_PLACING};
        }
        return;
    }

    policy->light_periods = busiest < RELEASE_CORE_PERMILLE ? policy->light_periods + 1 : 0;
    if (policy->light_periods >= PLACEMENT_RELEASE_PERIODS) {
        release_placement(orchestrator, work, plan);
        return;
    }
    bool urgent = changes && needs_system_return(orchestrator, work, plan);
    policy->change_periods = better ? policy->change_periods + 1 : 0;
    if (urgent || policy->change_periods >= PLACEMENT_CHANGE_PERIODS) {
        adopt_layout(work, plan);
        policy->change_periods = 0;
    } else if (!better) {
        seat_new_threads(orchestrator, work, plan);
    }
}

void orchestrator_plan(const Orchestrator *orchestrator, const OrchestratorCoreSample *sample,
                       OrchestratorPlan *plan)
{
    PolicyWork work = {0};
    *plan = (OrchestratorPlan){.policy = orchestrator->policy};
    measure_load(orchestrator, sample, &work);
    order_movable_threads(orchestrator, &work, plan);
    propose_layout(orchestrator, plan, &work);
    plan->result.busiest_core_permille = busiest_core(work.current_load);
    plan->result.planned_core_permille = busiest_core(work.planned_load);
    update_placement(orchestrator, &work, plan);
    for (size_t index = 0; index < orchestrator->thread_count; index++) {
        if (work.threads[index].client_index < ORCHESTRATOR_MAX_THREADS) {
            plan->desired_core_masks[index] = plan->desired_core_masks[work.threads[index].client_index];
        }
    }
    plan->result.mode = plan->policy.mode;
}
