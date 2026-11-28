#pragma once

#include "localcore_core_api.h"
#include "ggml.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

// Request-scoped, token-weighted graph completion, not an elapsed-time estimate.
// A token batch earns its share only as its actual compute nodes finish. View-only
// nodes do not count. 100% is published only after the corresponding helper succeeds.
class PrefillProgress {
public:
    struct Phase {
        const char * name;
        int64_t total = 0;
        int64_t completed = 0;
        int32_t last_value = -1;
        int64_t elapsed_ms = 0;
    };

    struct Graph {
        PrefillProgress & owner;
        bool vision;
        Phase * phase = nullptr;
        int64_t tokens = 0;
        int nodes = 0;
        int done = 0;
        std::unordered_map<ggml_tensor *, int> checkpoints;

        static void begin(ggml_cgraph * graph, int64_t tokens, void * opaque) {
            static_cast<Graph *>(opaque)->prepare(graph, tokens);
        }

        static bool eval(ggml_tensor * tensor, bool ask, void * opaque) {
            auto & self = *static_cast<Graph *>(opaque);
            // 不参与计量的图（预填充已完成的 decode / MTP 图）：不订阅、不回调。
            if (self.phase == nullptr) return ask ? false : true;
            const auto found = self.checkpoints.find(tensor);
            if (ask) return found != self.checkpoints.end();
            self.owner.check_cancelled();
            if (!self.owner.active) return true;
            // 进度是 best-effort：节点顺序异常时静默跳过该图，绝不让推理中断。
            if (found == self.checkpoints.end() || found->second <= self.done) return true;
            self.done = found->second;
            const double partial = double(self.tokens) * self.done / self.nodes;
            self.owner.publish(*self.phase, self.phase->completed + partial);
            if (self.done == self.nodes) self.phase->completed += self.tokens;
            return true;
        }

        void verify() const {
            // 节点未走完只影响进度显示，不作为推理失败条件。
        }

        void prepare(ggml_cgraph * graph, int64_t work_tokens) {
            checkpoints.clear();
            owner.check_cancelled();
            if (owner.active) verify();
            // The next LLM graph follows successful visual encoding and output copy.
            if (owner.active && !vision && owner.image_chunk) owner.finish(owner.image);
            // 预填充已 100% 后进入 decode / MTP 图：这些 token 不属于预填充总量，
            // 直接不计量，避免 completed + tokens > total 误报「进度总量不一致」。
            // 非 vision 且 context 已完成时 phase 置空，eval 会跳过该图。
            if (owner.active && !vision && !owner.image_chunk && owner.context.total > 0
                    && owner.context.completed >= owner.context.total) {
                phase = nullptr;
                tokens = 0;
                checkpoints.clear();
                return;
            }
            phase = owner.active ? (vision ? &owner.image : owner.image_chunk ? &owner.image_context : &owner.context) : nullptr;
            tokens = vision ? owner.chunk_tokens : work_tokens;
            // 预填充阶段的 token 也要钳制到剩余量：某些引擎路径（MTP hidden-state、
            // 视觉 token 复制）会在同一阶段多触发一次图，超额 token 不应使推理失败。
            if (owner.active && phase != nullptr) {
                if (tokens <= 0) {
                    phase = nullptr;
                    tokens = 0;
                } else if (phase->completed + tokens > phase->total) {
                    tokens = phase->total - phase->completed;
                    if (tokens <= 0) { phase = nullptr; tokens = 0; }
                }
            }
            if (phase == nullptr) { checkpoints.clear(); return; }
            std::vector<ggml_tensor *> compute_nodes;
            for (int i = 0; i < ggml_graph_n_nodes(graph); ++i) {
                ggml_tensor * node = ggml_graph_node(graph, i);
                switch (node->op) {
                    case GGML_OP_NONE: case GGML_OP_RESHAPE: case GGML_OP_VIEW:
                    case GGML_OP_PERMUTE: case GGML_OP_TRANSPOSE: break;
                    default: compute_nodes.push_back(node); break;
                }
            }
            nodes = static_cast<int>(compute_nodes.size());
            done = 0;
            if (nodes == 0) { phase = nullptr; tokens = 0; checkpoints.clear(); return; }
            // About one checkpoint per 1% of a graph. The existing scheduler batches
            // intervening nodes and synchronizes before its ask=false callback.
            const int stride = std::max(1, (nodes + 99) / 100);
            for (int i = stride; i < nodes; i += stride) checkpoints.emplace(compute_nodes[i - 1], i);
            checkpoints.emplace(compute_nodes.back(), nodes);
            if (owner.active) owner.publish(*phase, phase->completed);
        }
    };

    explicit PrefillProgress(std::atomic_bool & cancelled)
        : llm{*this, false}, vision{*this, true}, cancelled(cancelled) {}

    Graph llm;
    Graph vision;
    Phase context{"context"};
    Phase image{"image"};
    Phase image_context{"image_context"};
    bool active = false;
    bool image_chunk = false;
    int64_t chunk_tokens = 0;

    void start(localcore_progress_callback callback, void * user_data,
               localcore_progress_callback2 callback2, void * user_data2) {
        this->callback = callback;
        this->user_data = user_data;
        this->callback2 = callback2;
        this->user_data2 = user_data2;
        active = callback != nullptr || callback2 != nullptr;
        context = {"context"};
        image = {"image"};
        image_context = {"image_context"};
        llm.phase = vision.phase = nullptr;
        llm.checkpoints.clear();
        vision.checkpoints.clear();
        current = nullptr;
        image_chunk = false;
        chunk_tokens = 0;
    }

    void stop() {
        active = false;
        callback = nullptr;
        user_data = nullptr;
        callback2 = nullptr;
        user_data2 = nullptr;
        llm.phase = vision.phase = nullptr;
        llm.checkpoints.clear();
        vision.checkpoints.clear();
    }

    void preparing(const char * phase) {
        check_cancelled();
        if (active && callback != nullptr) callback(phase, 0, 0, user_data);
        if (active && callback2 != nullptr) callback2(phase, 0, 0, 0, user_data2);
        check_cancelled();
    }

    void select_chunk(bool is_image, int64_t tokens) {
        check_cancelled();
        image_chunk = is_image;
        chunk_tokens = tokens;
        if (active) publish(is_image ? image : context, (is_image ? image : context).completed);
    }

    void finish_chunk() {
        check_cancelled();
        if (!active) return;
        llm.verify();
        vision.verify();
        finish(image_chunk ? image_context : context);
    }

    void verify_complete() {
        // 忠实记录：不补报、不钳制、不掩盖。完成量与总量不符时把真实差距
        // 通过阶段通道打出来（含各阶段实际 done/total 与 wall-clock 耗时），
        // 让「预填充 100% 却迟迟不出字」这类问题在日志里留下证据，而不是
        // 悄悄补成 100% 把卡点抹掉。此函数不抛异常，避免吞掉推理结果。
        if (!active) return;
        for (Phase * phase : {&context, &image, &image_context}) {
            if (phase->total > 0 && std::llround(phase->completed) != phase->total) {
                const std::string note = std::string("进度校验: 阶段=") + phase->name
                        + " 完成=" + std::to_string(std::llround(phase->completed))
                        + "/" + std::to_string(phase->total)
                        + " 耗时=" + std::to_string(phase->elapsed_ms) + "ms (未补齐)";
                preparing(note.c_str());
            }
        }
    }

    void check_cancelled() const {
        if (cancelled.load(std::memory_order_relaxed)) throw std::runtime_error("推理已取消");
    }

    static bool should_abort(void * opaque) {
        return static_cast<PrefillProgress *>(opaque)->cancelled.load(std::memory_order_relaxed);
    }

private:
    std::atomic_bool & cancelled;
    localcore_progress_callback callback = nullptr;
    void * user_data = nullptr;
    localcore_progress_callback2 callback2 = nullptr;
    void * user_data2 = nullptr;
    Phase * current = nullptr;
    std::chrono::steady_clock::time_point phase_since;

    void finish(Phase & phase) {
        if (phase.total > 0 && phase.completed == phase.total && phase.last_value != 10000) {
            publish(phase, phase.completed, true);
        }
    }

    void publish(Phase & phase, double completed, bool finished = false) {
        if (!active || phase.total == 0) return;
        const int32_t value = finished ? 10000 : std::min(9999, static_cast<int>(std::floor(completed / phase.total * 10000)));
        const auto now = std::chrono::steady_clock::now();
        const bool switched = current != &phase;
        if (switched && current != nullptr) {
            current->elapsed_ms += std::chrono::duration_cast<std::chrono::milliseconds>(now - phase_since).count();
        }
        if (switched) {
            current = &phase;
            phase_since = now;
        }
        phase.last_value = value;
        if (callback != nullptr) callback(phase.name, value, 10000, user_data);
        if (callback2 != nullptr) {
            const int64_t elapsed = phase.elapsed_ms
                    + std::chrono::duration_cast<std::chrono::milliseconds>(now - phase_since).count();
            callback2(phase.name, static_cast<int32_t>(std::llround(completed)),
                    static_cast<int32_t>(phase.total), elapsed, user_data2);
        }
    }
};
