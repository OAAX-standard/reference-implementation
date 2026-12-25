/*
 * Regression test: the runtime queues must not depend on which or how many threads use them,
 * and no accepted request may be left unanswered.
 *
 * With the former lock-free queue every enqueuing thread held its own part of a fixed pool
 * (never recycled on aarch64, exhausted by more than 32 live threads), and a worker could find
 * the queue empty although an input was waiting.
 *
 *   queue_test [reload|inputs|outputs|contention|backlog]    (default: all)
 */
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "oaax_runtime.h"

// ONNX model: y = Identity(x), x and y are float[1].
static const unsigned char MODEL[] = {0x08, 0x08, 0x3a, 0x37, 0x0a, 0x10, 0x0a, 0x01, 0x78, 0x12, 0x01, 0x79, 0x22,
                                      0x08, 0x49, 0x64, 0x65, 0x6e, 0x74, 0x69, 0x74, 0x79, 0x12, 0x01, 0x67, 0x5a,
                                      0x0f, 0x0a, 0x01, 0x78, 0x12, 0x0a, 0x0a, 0x08, 0x08, 0x01, 0x12, 0x04, 0x0a,
                                      0x02, 0x08, 0x01, 0x62, 0x0f, 0x0a, 0x01, 0x79, 0x12, 0x0a, 0x0a, 0x08, 0x08,
                                      0x01, 0x12, 0x04, 0x0a, 0x02, 0x08, 0x01, 0x42, 0x04, 0x0a, 0x00, 0x10, 0x0d};

#define CHECK(cond, msg)                                                                                           \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            const char* err = runtime_get_error();                                                                 \
            std::cerr << "FAIL: " << msg << " (line " << __LINE__ << ", " << (err ? err : "") << ")" << std::endl; \
            std::_Exit(1); /* threads may still be running */                                                      \
        }                                                                                                          \
    } while (0)

static char* dup_str(const char* s) {
    char* copy = (char*)malloc(strlen(s) + 1);
    strcpy(copy, s);
    return copy;
}

static void free_tensors(Tensors* t) {
    for (int i = 0; i < t->num_tensors; ++i) {
        free(t->tensors[i].name);
        free(t->tensors[i].shape);
        free(t->tensors[i].data);
    }
    free(t->tensors);
    free(t);
}

// Returns false if the runtime refused the input.
static bool enqueue(int id) {
    Tensors* t = (Tensors*)calloc(1, sizeof(Tensors));
    t->id = id;
    t->num_tensors = 1;
    t->tensors = (TensorDescriptor*)calloc(1, sizeof(TensorDescriptor));
    TensorDescriptor& td = t->tensors[0];
    td.name = dup_str("x");
    td.data_type = DATA_TYPE_FLOAT;
    td.rank = 1;
    td.shape = (int*)malloc(sizeof(int));
    td.shape[0] = 1;
    td.data_size = sizeof(float);
    td.data = calloc(1, sizeof(float));
    if (runtime_enqueue_input(0, t) == RUNTIME_STATUS_SUCCESS) return true;
    free_tensors(t);
    return false;
}

static void retrieve(int count, const std::string& what) {
    for (int i = 0; i < count; ++i) {
        int model_id = -1;
        Tensors* out = nullptr;
        CHECK(runtime_retrieve_output(&model_id, &out, 5000) == RUNTIME_STATUS_SUCCESS,
              what << ": only " << i << " of " << count << " outputs arrived");
        free_tensors(out);
    }
}

static void start(const char* replicas) {
    const char* keys[] = {"log_level", "num_replicas", "num_intra_threads"};
    const char* values[] = {"4", replicas, "1"};
    CHECK(runtime_init(Config{3, keys, values}) == RUNTIME_STATUS_SUCCESS, "init failed");
    ModelConfig model{};
    model.model_data = MODEL;
    model.model_size = sizeof(MODEL);
    CHECK(runtime_load_models(1, &model) == RUNTIME_STATUS_SUCCESS, "load failed");
}

static void stop() { CHECK(runtime_cleanup() == RUNTIME_STATUS_SUCCESS, "cleanup failed"); }

// The host's own threads come and go around every load, so the runtime's worker threads and the
// enqueuing thread keep getting different thread ids (glibc reuses them otherwise).
static void test_reload() {
    for (int cycle = 1; cycle <= 200; ++cycle) {
        std::atomic<bool> release{false};
        std::vector<std::thread> others;
        for (int i = 0; i < (cycle * 29) % 47; ++i)
            others.emplace_back([&] {
                while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            });
        start("2");
        bool accepted = true;
        std::thread([&] {
            for (int i = 0; i < 4; ++i) accepted = enqueue(i) && accepted;
        }).join();
        CHECK(accepted, "reload: input refused in cycle " << cycle);
        retrieve(4, "reload: cycle " + std::to_string(cycle));
        stop();
        release = true;
        for (auto& t : others) t.join();
    }
}

// Many host threads alive at once, one input each.
static void test_inputs() {
    constexpr int THREADS = 100;
    start("1");
    std::atomic<int> done{0}, refused{0};
    std::vector<std::thread> hosts;
    for (int i = 0; i < THREADS; ++i)
        hosts.emplace_back([&, i] {
            if (!enqueue(i)) ++refused;
            ++done;
            while (done < THREADS) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        });
    for (auto& t : hosts) t.join();
    CHECK(refused == 0, "inputs: " << refused << " of " << THREADS << " threads had their input refused");
    retrieve(THREADS, "inputs");
    stop();
}

// Many runtime worker threads alive at once, all producing outputs.
static void test_outputs() {
    start("64");
    for (int round = 0; round < 20; ++round) {
        for (int i = 0; i < 200; ++i) CHECK(enqueue(i), "outputs: input refused in round " << round);
        retrieve(200, "outputs: round " + std::to_string(round));
    }
    stop();
}

// Many writers and many workers on an almost empty queue: every request must be answered.
static void test_contention() {
    constexpr int WRITERS = 24, EACH = 1000;
    for (int round = 0; round < 3; ++round) {
        start("24");
        std::atomic<int> in_flight{0}, refused{0};
        std::vector<std::thread> writers;
        for (int w = 0; w < WRITERS; ++w)
            writers.emplace_back([&] {
                for (int i = 0; i < EACH; ++i) {
                    while (in_flight >= 256) std::this_thread::yield();
                    ++in_flight;
                    if (!enqueue(i)) ++refused, --in_flight;
                }
            });
        for (int got = 0; got < WRITERS * EACH; ++got) {
            retrieve(1, "contention: round " + std::to_string(round) + " after " + std::to_string(got));
            --in_flight;
        }
        for (auto& t : writers) t.join();
        CHECK(refused == 0, "contention: " << refused << " inputs refused");
        stop();
    }
}

// A host that reads late must still find every output, again and again.
static void test_backlog() {
    start("2");
    for (int round = 0; round < 5; ++round) {
        for (int i = 0; i < 900; ++i) CHECK(enqueue(i), "backlog: input refused in round " << round);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        retrieve(900, "backlog: round " + std::to_string(round));
    }
    stop();
}

int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    const std::pair<const char*, void (*)()> tests[] = {{"reload", test_reload},
                                                        {"inputs", test_inputs},
                                                        {"outputs", test_outputs},
                                                        {"contention", test_contention},
                                                        {"backlog", test_backlog}};
    for (const auto& [name, run] : tests) {
        if (!only.empty() && only != name) continue;
        run();
        std::cout << "PASS: " << name << std::endl;
    }
    std::cout << "All tests passed" << std::endl;
    return 0;
}
