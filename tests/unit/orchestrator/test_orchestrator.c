#include "orchestrator.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>

enum {
    CORE_ZERO = 1u << 0,
    CORE_ONE = 1u << 1,
    CORE_TWO = 1u << 2,
    PROGRAM_PRIORITY = 59,
    LOCK_WAIT_PRIORITY = 58,
    SYSTEM_PRIORITY = 63,
    MOCK_HANDLE_COUNT = ORCHESTRATOR_MAX_THREADS + 2
};

struct GuestProcess {
    unsigned int process_number;
};

typedef struct MockPlatform {
    uint32_t core_masks[MOCK_HANDLE_COUNT];
    uint32_t preferred_cores[MOCK_HANDLE_COUNT];
    uint32_t priorities[MOCK_HANDLE_COUNT];
    uint32_t affinity_calls;
    uint32_t priority_calls;
    bool fail_next_priority;
    bool fail_next_affinity;
} MockPlatform;

typedef struct ReplayThread {
    OrchestratorThreadId thread_id;
    OrchestratorThreadRole role;
    uint32_t initial_mask;
    OrchestratorThreadId client_thread_id;
} ReplayThread;

typedef struct ReplayFrame {
    uint32_t demand[7];
    uint32_t system_demand;
    OrchestratorMode expected_mode;
    uint32_t expected_queue_mask;
    uint32_t expected_visitor_mask;
} ReplayFrame;

static GuestProcess game = {1};
static GuestProcess other_game = {2};

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);       \
            exit(EXIT_FAILURE);                                                 \
        }                                                                       \
    } while (0)

static RuntimeStatus mock_set_affinity(void *data, uintptr_t native_thread, uint32_t core, uint32_t mask)
{
    MockPlatform *platform = data;
    CHECK(native_thread < MOCK_HANDLE_COUNT);
    CHECK(core == ORCHESTRATOR_NO_PREFERRED_CORE ||
          (core < ORCHESTRATOR_CORE_COUNT && (mask & (UINT32_C(1) << core)) != 0));
    CHECK(mask != ORCHESTRATOR_SYSTEM_CORE || platform->priorities[native_thread] == SYSTEM_PRIORITY);
    platform->affinity_calls++;
    if (platform->fail_next_affinity) {
        platform->fail_next_affinity = false;
        return RUNTIME_STATUS_IO_ERROR;
    }
    platform->core_masks[native_thread] = mask;
    platform->preferred_cores[native_thread] = core;
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_get_affinity(void *data, uintptr_t thread, uint32_t *core, uint32_t *mask)
{
    MockPlatform *platform = data;
    CHECK(thread < MOCK_HANDLE_COUNT);
    *core = platform->preferred_cores[thread];
    *mask = platform->core_masks[thread];
    return RUNTIME_STATUS_OK;
}

static RuntimeStatus mock_set_priority(void *data, uintptr_t native_thread, uint32_t priority)
{
    MockPlatform *platform = data;
    CHECK(native_thread < MOCK_HANDLE_COUNT);
    platform->priority_calls++;
    if (platform->fail_next_priority) {
        platform->fail_next_priority = false;
        return RUNTIME_STATUS_IO_ERROR;
    }
    platform->priorities[native_thread] = priority;
    return RUNTIME_STATUS_OK;
}

static Orchestrator *create_orchestrator(MockPlatform *platform, uint32_t cores)
{
    const OrchestratorPlatformOps ops = {
        .set_affinity = mock_set_affinity, .set_priority = mock_set_priority, .get_affinity = mock_get_affinity
    };
    Orchestrator *orchestrator;
    CHECK(orchestrator_create(&ops, platform, cores, &orchestrator) == RUNTIME_STATUS_OK);
    return orchestrator;
}

static OrchestratorThreadRegistration registration(GuestProcess *process, OrchestratorThreadId thread_id,
                                                   OrchestratorThreadRole role, uint32_t mask,
                                                   uint32_t allowed)
{
    return (OrchestratorThreadRegistration){
        .process = process,
        .thread_id = thread_id,
        .native_thread = (uintptr_t)thread_id,
        .role = role,
        .allowed_core_mask = allowed,
        .current_core_mask = mask,
        .base_priority = PROGRAM_PRIORITY,
        .current_priority = PROGRAM_PRIORITY
    };
}

static void register_thread(Orchestrator *orchestrator, MockPlatform *platform,
                            const OrchestratorThreadRegistration *thread)
{
    CHECK(orchestrator_thread_created(orchestrator, thread) == RUNTIME_STATUS_OK);
    platform->core_masks[thread->native_thread] = thread->current_core_mask;
    for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; ++core)
        if (thread->current_core_mask & (UINT32_C(1) << core)) {
            platform->preferred_cores[thread->native_thread] = core;
            break;
        }
    platform->priorities[thread->native_thread] = thread->current_priority;
}

static void add_thread(Orchestrator *orchestrator, MockPlatform *platform, OrchestratorThreadId thread_id,
                       OrchestratorThreadRole role, uint32_t mask, uint32_t load)
{
    OrchestratorThreadRegistration thread = registration(&game, thread_id, role, mask, ORCHESTRATOR_ALL_CORES);
    register_thread(orchestrator, platform, &thread);
    CHECK(orchestrator_thread_sample(orchestrator, thread_id, load) == RUNTIME_STATUS_OK);
}

static OrchestratorRebalanceResult rebalance(Orchestrator *orchestrator, const OrchestratorCoreSample *sample)
{
    OrchestratorRebalanceResult result;
    CHECK(orchestrator_rebalance(orchestrator, sample, &result) == RUNTIME_STATUS_OK);
    return result;
}

static const ReplayThread replay_threads[] = {
    {4, ORCHESTRATOR_GAME_MAIN, CORE_ONE, 0},
    {44, ORCHESTRATOR_DXVK_QUEUE, ORCHESTRATOR_SYSTEM_CORE, 0},
    {48, ORCHESTRATOR_GUEST_WORKER, CORE_TWO, 0},
    {52, ORCHESTRATOR_GUEST_WORKER, CORE_ZERO, 0},
    {40, ORCHESTRATOR_GUEST_WORKER, CORE_ZERO, 0},
    {36, ORCHESTRATOR_GUEST_WORKER, CORE_ZERO, 0},
    {5, ORCHESTRATOR_SERVER_CONNECTION, CORE_ONE, 4}
};

static const ReplayFrame replay_frames[] = {
    {{760, 620, 550, 260, 80, 40, 8}, 370, ORCHESTRATOR_WATCHING, ORCHESTRATOR_SYSTEM_CORE, CORE_ZERO},
    {{760, 620, 550, 260, 80, 40, 8}, 370, ORCHESTRATOR_PLACING, CORE_ZERO, ORCHESTRATOR_SYSTEM_CORE},
    {{760, 620, 550, 260, 80, 40, 8}, 370, ORCHESTRATOR_PLACING, CORE_ZERO, ORCHESTRATOR_SYSTEM_CORE},
    {{190, 155, 137, 65, 20, 10, 2}, 200, ORCHESTRATOR_PLACING, CORE_ZERO, ORCHESTRATOR_SYSTEM_CORE},
    {{190, 155, 137, 65, 20, 10, 2}, 200, ORCHESTRATOR_PLACING, CORE_ZERO, ORCHESTRATOR_SYSTEM_CORE},
    {{190, 155, 137, 65, 20, 10, 2}, 200, ORCHESTRATOR_WATCHING, ORCHESTRATOR_SYSTEM_CORE,
     ORCHESTRATOR_APPLICATION_CORES}
};

static void register_replay_thread(Orchestrator *orchestrator, MockPlatform *platform, size_t index)
{
    const ReplayThread *thread = &replay_threads[index];
    OrchestratorThreadRegistration input = registration(&game, thread->thread_id, thread->role,
                                                          thread->initial_mask, ORCHESTRATOR_ALL_CORES);
    input.client_thread_id = thread->client_thread_id;
    if (thread->initial_mask == ORCHESTRATOR_SYSTEM_CORE) {
        input.current_priority = SYSTEM_PRIORITY;
    }
    register_thread(orchestrator, platform, &input);
}

static OrchestratorCoreSample replay_sample(Orchestrator *orchestrator, const MockPlatform *platform,
                                           const ReplayFrame *frame)
{
    OrchestratorCoreSample sample = {{0, 0, 0, frame->system_demand}};
    for (size_t index = 0; index < sizeof(replay_threads) / sizeof(replay_threads[0]); index++) {
        OrchestratorThreadId thread_id = replay_threads[index].thread_id;
        uint32_t demand = frame->demand[index];
        CHECK(orchestrator_thread_sample(orchestrator, thread_id, demand) == RUNTIME_STATUS_OK);
        uint32_t mask = platform->core_masks[(size_t)thread_id];
        uint32_t cores = 0;
        for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; core++) {
            if ((mask & (UINT32_C(1) << core)) != 0) {
                cores++;
            }
        }
        CHECK(cores != 0);
        for (uint32_t core = 0; core < ORCHESTRATOR_CORE_COUNT; core++) {
            if ((mask & (UINT32_C(1) << core)) != 0) {
                sample.busy_permille[core] += demand / cores;
                if (sample.busy_permille[core] > ORCHESTRATOR_FULL_CORE_PERMILLE) {
                    sample.busy_permille[core] = ORCHESTRATOR_FULL_CORE_PERMILLE;
                }
            }
        }
    }
    return sample;
}

static void replay_placement_and_release(void)
{
    MockPlatform forward = {0};
    MockPlatform reverse = {0};
    Orchestrator *first = create_orchestrator(&forward, ORCHESTRATOR_ALL_CORES);
    Orchestrator *second = create_orchestrator(&reverse, ORCHESTRATOR_ALL_CORES);
    for (size_t index = 0; index < 6; index++) {
        register_replay_thread(first, &forward, index);
        register_replay_thread(second, &reverse, 5 - index);
    }
    register_replay_thread(first, &forward, 6);
    register_replay_thread(second, &reverse, 6);
    for (size_t index = 0; index < sizeof(replay_frames) / sizeof(replay_frames[0]); index++) {
        const ReplayFrame *frame = &replay_frames[index];
        OrchestratorCoreSample first_sample = replay_sample(first, &forward, frame);
        OrchestratorCoreSample second_sample = replay_sample(second, &reverse, frame);
        OrchestratorRebalanceResult first_result = rebalance(first, &first_sample);
        OrchestratorRebalanceResult second_result = rebalance(second, &second_sample);
        CHECK(first_result.mode == frame->expected_mode && second_result.mode == frame->expected_mode);
        CHECK(first_result.busiest_core_permille == second_result.busiest_core_permille);
        CHECK(first_result.planned_core_permille == second_result.planned_core_permille);
        CHECK(first_result.affinities_changed == second_result.affinities_changed);
        CHECK(forward.core_masks[4] == CORE_ONE && forward.core_masks[5] == CORE_ONE);
        CHECK(forward.core_masks[44] == frame->expected_queue_mask);
        CHECK(forward.core_masks[52] == frame->expected_visitor_mask);
        CHECK(forward.priorities[44] == (frame->expected_queue_mask == ORCHESTRATOR_SYSTEM_CORE
                                           ? SYSTEM_PRIORITY : PROGRAM_PRIORITY));
        if (index == 0) {
            CHECK(first_result.busiest_core_permille == 990 && first_result.affinities_changed == 0);
        } else if (index == 1) {
            CHECK(first_result.planned_core_permille == 768);
        } else if (index == 2) {
            CHECK(first_result.affinities_changed == 0);
        }
        for (size_t thread_index = 0; thread_index < sizeof(replay_threads) / sizeof(replay_threads[0]); thread_index++) {
            size_t native_thread = (size_t)replay_threads[thread_index].thread_id;
            CHECK(forward.core_masks[native_thread] == reverse.core_masks[native_thread]);
            CHECK(forward.priorities[native_thread] == reverse.priorities[native_thread]);
        }
    }
    orchestrator_destroy(first);
    orchestrator_destroy(second);
}

static void a_heavy_visitor_immediately_returns_to_application_cores(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    for (size_t index = 0; index < sizeof(replay_threads) / sizeof(replay_threads[0]); index++) {
        register_replay_thread(orchestrator, &platform, index);
    }
    OrchestratorCoreSample sample = replay_sample(orchestrator, &platform, &replay_frames[0]);
    CHECK(rebalance(orchestrator, &sample).mode == ORCHESTRATOR_WATCHING);
    CHECK(rebalance(orchestrator, &sample).mode == ORCHESTRATOR_PLACING);
    CHECK(platform.core_masks[52] == ORCHESTRATOR_SYSTEM_CORE);
    ReplayFrame pressure = replay_frames[0];
    pressure.demand[3] = 520;
    sample = replay_sample(orchestrator, &platform, &pressure);
    CHECK(rebalance(orchestrator, &sample).mode == ORCHESTRATOR_PLACING);
    CHECK((platform.core_masks[52] & ORCHESTRATOR_APPLICATION_CORES) != 0);
    CHECK(platform.priorities[52] == PROGRAM_PRIORITY);
    orchestrator_destroy(orchestrator);
}

static void a_new_thread_uses_the_quietest_core_and_reseating_waits_two_periods(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    for (size_t index = 0; index < sizeof(replay_threads) / sizeof(replay_threads[0]); index++) {
        register_replay_thread(orchestrator, &platform, index);
    }
    replay_sample(orchestrator, &platform, &replay_frames[0]);
    CHECK(rebalance(orchestrator, NULL).busiest_core_permille == 970);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_PLACING);
    CHECK(platform.core_masks[44] == CORE_ZERO && platform.core_masks[52] == ORCHESTRATOR_SYSTEM_CORE);
    add_thread(orchestrator, &platform, 120, ORCHESTRATOR_GUEST_WORKER, ORCHESTRATOR_APPLICATION_CORES, 30);
    CHECK(rebalance(orchestrator, NULL).affinities_changed == 1 && platform.core_masks[120] == CORE_TWO);
    CHECK(orchestrator_thread_exited(orchestrator, 120) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_sample(orchestrator, 48, 900) == RUNTIME_STATUS_OK);
    CHECK(rebalance(orchestrator, NULL).affinities_changed == 0);
    CHECK(rebalance(orchestrator, NULL).affinities_changed != 0);
    orchestrator_destroy(orchestrator);
}

static void server_connection_load_and_affinity_follow_the_client(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_GAME_MAIN, CORE_ZERO, 820);
    add_thread(orchestrator, &platform, 2, ORCHESTRATOR_GUEST_WORKER, CORE_ZERO, 380);
    add_thread(orchestrator, &platform, 3, ORCHESTRATOR_GUEST_WORKER, CORE_ONE, 50);
    OrchestratorThreadRegistration main_server = registration(&game, 4, ORCHESTRATOR_SERVER_CONNECTION,
                                                                CORE_ZERO, ORCHESTRATOR_ALL_CORES);
    OrchestratorThreadRegistration worker_server = registration(&game, 5, ORCHESTRATOR_SERVER_CONNECTION,
                                                                  CORE_ZERO, ORCHESTRATOR_ALL_CORES);
    main_server.client_thread_id = 1;
    worker_server.client_thread_id = 2;
    register_thread(orchestrator, &platform, &main_server);
    register_thread(orchestrator, &platform, &worker_server);
    CHECK(orchestrator_thread_sample(orchestrator, 4, 60) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_sample(orchestrator, 5, 30) == RUNTIME_STATUS_OK);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_WATCHING);
    OrchestratorRebalanceResult result = rebalance(orchestrator, NULL);
    CHECK(result.mode == ORCHESTRATOR_PLACING && result.planned_core_permille == 880);
    CHECK(platform.core_masks[1] == CORE_ZERO && platform.core_masks[4] == CORE_ZERO);
    CHECK(platform.core_masks[2] == CORE_ONE && platform.core_masks[5] == CORE_ONE);
    CHECK(orchestrator_thread_exited(orchestrator, 2) == RUNTIME_STATUS_OK);
    add_thread(orchestrator, &platform, 2, ORCHESTRATOR_GUEST_WORKER, CORE_TWO, 0);
    rebalance(orchestrator, NULL);
    CHECK(platform.core_masks[5] == CORE_ONE);
    orchestrator_destroy(orchestrator);
}

static void a_quiet_main_and_recently_heavy_guest_do_not_visit_the_system_core(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_GAME_MAIN, CORE_ONE, 990);
    add_thread(orchestrator, &platform, 2, ORCHESTRATOR_GUEST_WORKER, CORE_ONE, 950);
    add_thread(orchestrator, &platform, 3, ORCHESTRATOR_DXVK_QUEUE, ORCHESTRATOR_SYSTEM_CORE, 80);
    add_thread(orchestrator, &platform, 4, ORCHESTRATOR_FEX, CORE_TWO, 50);
    add_thread(orchestrator, &platform, 5, ORCHESTRATOR_GUEST_WORKER, CORE_ZERO, 50);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_WATCHING);
    CHECK(orchestrator_thread_sample(orchestrator, 1, 283) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_sample(orchestrator, 2, 260) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_sample(orchestrator, 3, 682) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_sample(orchestrator, 4, 444) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_sample(orchestrator, 5, 416) == RUNTIME_STATUS_OK);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_PLACING);
    CHECK((platform.core_masks[1] & ORCHESTRATOR_SYSTEM_CORE) == 0);
    CHECK((platform.core_masks[2] & ORCHESTRATOR_SYSTEM_CORE) == 0);
    orchestrator_destroy(orchestrator);
}

static void compiler_workers_avoid_the_game_main_core_when_an_alternative_exists(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_GAME_MAIN, CORE_ZERO, 700);
    add_thread(orchestrator, &platform, 2, ORCHESTRATOR_DXVK_COMPILER, CORE_ZERO, 500);
    add_thread(orchestrator, &platform, 3, ORCHESTRATOR_MESA_COMPILER, ORCHESTRATOR_SYSTEM_CORE, 220);
    add_thread(orchestrator, &platform, 4, ORCHESTRATOR_FEX, CORE_TWO, 510);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_WATCHING);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_PLACING);
    CHECK(platform.core_masks[2] == CORE_ONE);
    CHECK(platform.core_masks[1] == CORE_ZERO);
    CHECK(platform.core_masks[3] != platform.core_masks[1]);
    orchestrator_destroy(orchestrator);
}

static void fixed_affinity_and_application_roles_respect_their_domains(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    OrchestratorThreadRegistration fixed = registration(&game, 9, ORCHESTRATOR_GAME_MAIN,
                                                          CORE_ZERO, ORCHESTRATOR_ALL_CORES);
    fixed.affinity_fixed = true;
    register_thread(orchestrator, &platform, &fixed);
    CHECK(orchestrator_thread_sample(orchestrator, 9, 900) == RUNTIME_STATUS_OK);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_AUDIO, CORE_ZERO, 210);
    add_thread(orchestrator, &platform, 2, ORCHESTRATOR_IO, CORE_ZERO, 210);
    add_thread(orchestrator, &platform, 3, ORCHESTRATOR_FEX, CORE_ZERO, 210);
    add_thread(orchestrator, &platform, 4, ORCHESTRATOR_GUEST_WORKER, CORE_ZERO, 110);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_WATCHING);
    OrchestratorRebalanceResult result = rebalance(orchestrator, NULL);
    CHECK(result.mode == ORCHESTRATOR_PLACING && result.busiest_core_permille == 1640);
    CHECK(platform.core_masks[9] == CORE_ZERO);
    CHECK(platform.core_masks[1] == CORE_ONE && platform.core_masks[2] == CORE_TWO);
    for (size_t thread = 1; thread <= 4; thread++) {
        CHECK((platform.core_masks[thread] & ORCHESTRATOR_SYSTEM_CORE) == 0);
    }
    orchestrator_destroy(orchestrator);
}

static void the_policy_stays_watching_without_a_gain(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, CORE_ZERO);
    OrchestratorThreadRegistration first = registration(&game, 1, ORCHESTRATOR_GAME_MAIN, CORE_ZERO, CORE_ZERO);
    OrchestratorThreadRegistration second = registration(&game, 2, ORCHESTRATOR_GUEST_WORKER, CORE_ZERO, CORE_ZERO);
    register_thread(orchestrator, &platform, &first);
    register_thread(orchestrator, &platform, &second);
    CHECK(orchestrator_thread_sample(orchestrator, 1, 960) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_sample(orchestrator, 2, 70) == RUNTIME_STATUS_OK);
    for (unsigned int period = 0; period < 4; period++) {
        CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_WATCHING);
    }
    CHECK(platform.affinity_calls == 0);
    orchestrator_destroy(orchestrator);
}

static void mesa_queues_use_the_system_core_only_when_available_and_permitted(void)
{
    for (unsigned int use_system = 0; use_system <= 1; use_system++) {
        MockPlatform platform = {0};
        uint32_t cores = use_system ? ORCHESTRATOR_ALL_CORES : ORCHESTRATOR_APPLICATION_CORES;
        Orchestrator *orchestrator = create_orchestrator(&platform, cores);
        OrchestratorThreadRegistration queue = registration(&game, 1, ORCHESTRATOR_GUEST_WORKER, CORE_ONE, cores);
        OrchestratorThreadRegistration fixed = registration(&game, 2, ORCHESTRATOR_GUEST_WORKER, CORE_TWO, cores);
        fixed.affinity_fixed = true;
        register_thread(orchestrator, &platform, &queue);
        register_thread(orchestrator, &platform, &fixed);
        CHECK(orchestrator_mesa_queue_registered(orchestrator, 1, ORCHESTRATOR_MESA_QUEUE) == RUNTIME_STATUS_OK);
        CHECK(orchestrator_mesa_queue_registered(orchestrator, 2, ORCHESTRATOR_MESA_COMPILER) == RUNTIME_STATUS_OK);
        CHECK(orchestrator_mesa_queue_registered(orchestrator, 3, ORCHESTRATOR_MESA_QUEUE) == RUNTIME_STATUS_NOT_FOUND);
        CHECK(platform.affinity_calls == 0);
        CHECK(rebalance(orchestrator, NULL).affinities_changed == use_system);
        CHECK(platform.core_masks[1] == (use_system ? ORCHESTRATOR_SYSTEM_CORE : CORE_ONE));
        CHECK(platform.core_masks[2] == CORE_TWO);
        CHECK(platform.priorities[1] == (use_system ? SYSTEM_PRIORITY : PROGRAM_PRIORITY));
        orchestrator_destroy(orchestrator);
    }
}

static void lock_wait_boosts_nest_and_roll_back_failures(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_GAME_MAIN, CORE_ZERO, 0);
    add_thread(orchestrator, &platform, 2, ORCHESTRATOR_DXVK_QUEUE, ORCHESTRATOR_SYSTEM_CORE, 0);
    OrchestratorThreadRegistration audio = registration(&game, 3, ORCHESTRATOR_AUDIO,
                                                          CORE_TWO, ORCHESTRATOR_APPLICATION_CORES);
    audio.base_priority = 52;
    audio.current_priority = audio.base_priority;
    register_thread(orchestrator, &platform, &audio);
    rebalance(orchestrator, NULL);
    CHECK(orchestrator_lock_wait_started(orchestrator, 1) == RUNTIME_STATUS_OK);
    CHECK(platform.priorities[1] == LOCK_WAIT_PRIORITY);
    CHECK(orchestrator_lock_wait_started(orchestrator, 1) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_lock_wait_ended(orchestrator, 1) == RUNTIME_STATUS_OK);
    CHECK(platform.priorities[1] == LOCK_WAIT_PRIORITY);
    CHECK(orchestrator_lock_wait_ended(orchestrator, 1) == RUNTIME_STATUS_OK);
    CHECK(platform.priorities[1] == PROGRAM_PRIORITY && platform.priority_calls == 3);
    CHECK(orchestrator_lock_wait_started(orchestrator, 2) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_lock_wait_started(orchestrator, 3) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_lock_wait_ended(orchestrator, 2) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_lock_wait_ended(orchestrator, 3) == RUNTIME_STATUS_OK && platform.priority_calls == 3);
    platform.fail_next_priority = true;
    CHECK(orchestrator_lock_wait_started(orchestrator, 1) == RUNTIME_STATUS_IO_ERROR);
    CHECK(orchestrator_lock_wait_ended(orchestrator, 1) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(orchestrator_lock_wait_started(orchestrator, 1) == RUNTIME_STATUS_OK);
    platform.fail_next_priority = true;
    CHECK(orchestrator_lock_wait_ended(orchestrator, 1) == RUNTIME_STATUS_IO_ERROR);
    CHECK(platform.priorities[1] == LOCK_WAIT_PRIORITY);
    rebalance(orchestrator, NULL);
    CHECK(platform.priorities[1] == PROGRAM_PRIORITY);
    orchestrator_destroy(orchestrator);
}

static void refused_system_affinity_restores_priority_and_is_retried(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_DXVK_QUEUE, CORE_ZERO, 0);
    CHECK(orchestrator_lock_wait_started(orchestrator, 1) == RUNTIME_STATUS_OK);
    platform.fail_next_affinity = true;
    CHECK(orchestrator_rebalance(orchestrator, NULL, NULL) == RUNTIME_STATUS_IO_ERROR);
    CHECK(platform.core_masks[1] == CORE_ZERO && platform.priorities[1] == LOCK_WAIT_PRIORITY);
    CHECK(rebalance(orchestrator, NULL).affinities_changed == 1);
    CHECK(platform.core_masks[1] == ORCHESTRATOR_SYSTEM_CORE && platform.priorities[1] == SYSTEM_PRIORITY);
    CHECK(orchestrator_lock_wait_ended(orchestrator, 1) == RUNTIME_STATUS_OK);
    CHECK(platform.priorities[1] == SYSTEM_PRIORITY);
    orchestrator_destroy(orchestrator);
}

static void exits_drop_telemetry_and_boosts_without_touching_dead_handles(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_GAME_MAIN, CORE_ZERO, 900);
    add_thread(orchestrator, &platform, 2, ORCHESTRATOR_GUEST_WORKER, CORE_ZERO, 700);
    OrchestratorThreadRegistration survivor = registration(&other_game, 3, ORCHESTRATOR_AUDIO,
                                                            CORE_TWO, ORCHESTRATOR_ALL_CORES);
    register_thread(orchestrator, &platform, &survivor);
    CHECK(orchestrator_thread_sample(orchestrator, 3, 400) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_stalled(orchestrator, 3, true) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_lock_wait_started(orchestrator, 1) == RUNTIME_STATUS_OK);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_WATCHING);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_PLACING);
    uint32_t affinity_calls = platform.affinity_calls;
    uint32_t priority_calls = platform.priority_calls;
    orchestrator_process_exited(orchestrator, &game);
    CHECK(orchestrator_thread_sample(orchestrator, 1, 1) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(orchestrator_lock_wait_ended(orchestrator, 1) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(orchestrator_thread_exited(orchestrator, 2) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(orchestrator_thread_stalled(orchestrator, 3, false) == RUNTIME_STATUS_OK);
    CHECK(rebalance(orchestrator, NULL).busiest_core_permille == 400);
    CHECK(platform.affinity_calls == affinity_calls && platform.priority_calls == priority_calls);
    CHECK(orchestrator_thread_exited(orchestrator, 3) == RUNTIME_STATUS_OK);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_GAME_MAIN, CORE_ZERO, 0);
    CHECK(orchestrator_lock_wait_ended(orchestrator, 1) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(rebalance(orchestrator, NULL).mode == ORCHESTRATOR_WATCHING);
    orchestrator_destroy(orchestrator);
}

static void the_runtime_descriptor_cleans_up_on_process_exit(void)
{
    RuntimeContext *context;
    const RuntimeModule processes = {.name = "processes"};
    const RuntimeModule synchronization = {.name = "synchronization"};
    CHECK(runtime_create(&context) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(context, &processes) == RUNTIME_STATUS_OK);
    CHECK(runtime_register_module(context, &synchronization) == RUNTIME_STATUS_OK);
#ifdef CARAFE_TEST_ELF_DISCOVERY
    CHECK(runtime_discover_modules(context) == RUNTIME_STATUS_OK);
#else
    CHECK(runtime_register_module(context, &carafe_extension_orchestrator_module) == RUNTIME_STATUS_OK);
#endif
    CHECK(runtime_initialize(context) == RUNTIME_STATUS_OK);
    Orchestrator *orchestrator = orchestrator_runtime_instance(context);
    CHECK(orchestrator != NULL);
    OrchestratorThreadRegistration thread = registration(&game, 1, ORCHESTRATOR_GUEST_WORKER,
                                                          CORE_ZERO, ORCHESTRATOR_APPLICATION_CORES);
    CHECK(runtime_notify_process_created(context, &game) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_created(orchestrator, &thread) == RUNTIME_STATUS_OK);
    CHECK(runtime_notify_process_exited(context, &game) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_exited(orchestrator, 1) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(runtime_shutdown(context) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_runtime_instance(context) == NULL);
    CHECK(runtime_destroy(context) == RUNTIME_STATUS_OK);
}

static void pipeline_affinity_is_scoped_to_the_registered_native_thread(void)
{
    enum { CORE_ONE_INDEX = 1 };
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    add_thread(orchestrator, &platform, 1, ORCHESTRATOR_GAME_MAIN, CORE_ZERO | CORE_ONE, 900);
    add_thread(orchestrator, &platform, 2, ORCHESTRATOR_GUEST_WORKER, CORE_TWO, 100);
    platform.preferred_cores[1] = CORE_ONE_INDEX;
    OrchestratorThreadRegistration fixed = registration(&game, 3, ORCHESTRATOR_GUEST_WORKER,
                                                        CORE_TWO, ORCHESTRATOR_ALL_CORES);
    fixed.affinity_fixed = true;
    register_thread(orchestrator, &platform, &fixed);
    uint32_t outer, inner;
    CHECK(orchestrator_pipeline_begin(orchestrator, 1, &outer) == RUNTIME_STATUS_OK && outer);
    CHECK(platform.core_masks[1] == ORCHESTRATOR_APPLICATION_CORES);
    CHECK(platform.preferred_cores[1] == ORCHESTRATOR_NO_PREFERRED_CORE);
    CHECK(orchestrator_pipeline_begin(orchestrator, 1, &inner) == RUNTIME_STATUS_OK && !inner);
    CHECK(orchestrator_pipeline_begin(orchestrator, 3, &inner) == RUNTIME_STATUS_OK && !inner);
    CHECK(orchestrator_pipeline_end(orchestrator, 2, outer) == RUNTIME_STATUS_NOT_FOUND);
    (void)rebalance(orchestrator, NULL);
    CHECK(platform.core_masks[1] == ORCHESTRATOR_APPLICATION_CORES);
    CHECK(orchestrator_pipeline_end(orchestrator, 1, outer) == RUNTIME_STATUS_OK);
    CHECK(platform.core_masks[1] == (CORE_ZERO | CORE_ONE) && platform.preferred_cores[1] == CORE_ONE_INDEX);
    CHECK(orchestrator_pipeline_end(orchestrator, 1, outer) == RUNTIME_STATUS_NOT_FOUND);
    platform.fail_next_affinity = true;
    CHECK(orchestrator_pipeline_begin(orchestrator, 1, &inner) == RUNTIME_STATUS_IO_ERROR && !inner);
    CHECK(orchestrator_pipeline_begin(orchestrator, 1, &inner) == RUNTIME_STATUS_OK && inner != outer);
    platform.fail_next_affinity = true;
    CHECK(orchestrator_pipeline_end(orchestrator, 1, inner) == RUNTIME_STATUS_IO_ERROR);
    (void)rebalance(orchestrator, NULL);
    CHECK(platform.core_masks[1] != ORCHESTRATOR_APPLICATION_CORES);
    orchestrator_destroy(orchestrator);
}

static void explicit_application_affinity_survives_rebalance(void)
{
    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    OrchestratorThreadRegistration thread = registration(&game, 1, ORCHESTRATOR_GUEST_WORKER,
                                                          CORE_ZERO, ORCHESTRATOR_ALL_CORES);
    CHECK(orchestrator_thread_created(orchestrator, &thread) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_set_thread_affinity(orchestrator, 1, ORCHESTRATOR_SYSTEM_CORE) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(orchestrator_set_thread_affinity(orchestrator, 1, CORE_ONE | CORE_TWO) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_thread_sample(orchestrator, 1, 200) == RUNTIME_STATUS_OK);
    const OrchestratorCoreSample busy = {{50, 900, 900, 50}};
    for (unsigned period = 0; period < 4; ++period)
        (void)rebalance(orchestrator, &busy);
    CHECK(platform.core_masks[1] == (CORE_ONE | CORE_TWO) && platform.affinity_calls == 1);
    orchestrator_destroy(orchestrator);
}

static void thread_name_role_and_dxvk_core3_placement(void)
{
    CHECK(orchestrator_role_for_thread_name("dxvk-cs") == ORCHESTRATOR_DXVK_QUEUE);
    CHECK(orchestrator_role_for_thread_name("wined3d_cs") == ORCHESTRATOR_DXVK_QUEUE);
    CHECK(orchestrator_role_for_thread_name("vkd3d_queue") == ORCHESTRATOR_DXVK_QUEUE);
    CHECK(orchestrator_role_for_thread_name("dxvk-shader") == ORCHESTRATOR_DXVK_COMPILER);
    CHECK(orchestrator_role_for_thread_name("dxvk-shader-h") == ORCHESTRATOR_DXVK_COMPILER);
    CHECK(orchestrator_role_for_thread_name("dxvk-shader-n") == ORCHESTRATOR_DXVK_COMPILER);
    CHECK(orchestrator_role_for_thread_name("dxvk-shader-l") == ORCHESTRATOR_DXVK_COMPILER);
    CHECK(orchestrator_role_for_thread_name("other") == ORCHESTRATOR_GUEST_WORKER);
    CHECK(orchestrator_role_for_thread_name(NULL) == ORCHESTRATOR_GUEST_WORKER);

    MockPlatform platform = {0};
    Orchestrator *orchestrator = create_orchestrator(&platform, ORCHESTRATOR_ALL_CORES);
    OrchestratorThreadRegistration worker = registration(&game, 1, ORCHESTRATOR_GUEST_WORKER,
                                                         CORE_ZERO | CORE_ONE | CORE_TWO, ORCHESTRATOR_ALL_CORES);
    CHECK(orchestrator_thread_created(orchestrator, &worker) == RUNTIME_STATUS_OK);
    CHECK(orchestrator_set_thread_role(orchestrator, 1, ORCHESTRATOR_DXVK_QUEUE) == RUNTIME_STATUS_OK);
    CHECK(platform.core_masks[1] == ORCHESTRATOR_SYSTEM_CORE);
    CHECK(platform.priorities[1] == 63);
    CHECK(orchestrator_set_thread_role(orchestrator, 1, ORCHESTRATOR_GUEST_WORKER) == RUNTIME_STATUS_OK);
    CHECK(platform.core_masks[1] == ORCHESTRATOR_APPLICATION_CORES);
    CHECK(platform.priorities[1] == 59);
    orchestrator_destroy(orchestrator);
}

int main(void)
{
    replay_placement_and_release();
    a_heavy_visitor_immediately_returns_to_application_cores();
    a_new_thread_uses_the_quietest_core_and_reseating_waits_two_periods();
    server_connection_load_and_affinity_follow_the_client();
    a_quiet_main_and_recently_heavy_guest_do_not_visit_the_system_core();
    compiler_workers_avoid_the_game_main_core_when_an_alternative_exists();
    fixed_affinity_and_application_roles_respect_their_domains();
    the_policy_stays_watching_without_a_gain();
    mesa_queues_use_the_system_core_only_when_available_and_permitted();
    lock_wait_boosts_nest_and_roll_back_failures();
    refused_system_affinity_restores_priority_and_is_retried();
    exits_drop_telemetry_and_boosts_without_touching_dead_handles();
    the_runtime_descriptor_cleans_up_on_process_exit();
    pipeline_affinity_is_scoped_to_the_registered_native_thread();
    explicit_application_affinity_survives_rebalance();
    thread_name_role_and_dxvk_core3_placement();
    return EXIT_SUCCESS;
}
