#include "localcore_core_api.h"
#include "prefill_progress.h"

#include "chat.h"
#include "common.h"
#include "json.h"
#include "llama.h"
#include "llama-ext.h"
#include "gguf.h"
#include "ggml-cpp.h"
#include "mtmd-helper.h"
#include "mtmd.h"
#include "sampling.h"
#include "speculative.h"
#include "common/unicode.h"
#include <chrono>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifndef LOCALCORE_CORE_VERSION
#define LOCALCORE_CORE_VERSION "development"
#endif

#ifndef LOCALCORE_LLAMA_VERSION
#define LOCALCORE_LLAMA_VERSION "unknown"
#endif

// Android 上 stderr 无处可去，诊断必须走 logcat 才能被 adb 看到。
#if defined(__ANDROID__)
#include <android/log.h>
#define LC_LOG(...)  __android_log_print(ANDROID_LOG_INFO,  "LocalCoreCore", __VA_ARGS__)
#define LC_ERR(...)  __android_log_print(ANDROID_LOG_ERROR, "LocalCoreCore", __VA_ARGS__)
#else
#define LC_LOG(...)  do { std::fprintf(stderr, __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define LC_ERR(...)  do { std::fprintf(stderr, __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#endif

namespace {

template <typename T, void (*Free)(T *)>
using owned = std::unique_ptr<T, decltype(Free)>;

struct Engine {
    llama_model * model = nullptr;
    llama_context * context = nullptr;
    mtmd_context * vision = nullptr;
    // Draft model and its context are owned by spec_init; spec consumes them.
    // Declaration order matters: spec must be destroyed before spec_init.
    common_speculative_ptr spec;
    common_speculative_init_result_ptr spec_init;
    llama_tokens prompt_tokens;
    llama_token last_token = LLAMA_TOKEN_NULL;
    llama_pos next_position = 0;
    common_chat_templates_ptr templates;
    std::atomic_bool cancelled{false};
    PrefillProgress progress{cancelled};
    std::mutex operation;
    int32_t batch_size = 512;

    Engine() {
        llama_backend_init();
        llama_log_set([](ggml_log_level level, const char * text, void *) {
            if (level >= GGML_LOG_LEVEL_ERROR) std::fputs(text, stderr);
        }, nullptr);
        mtmd_helper_log_set([](ggml_log_level level, const char * text, void *) {
            if (level >= GGML_LOG_LEVEL_ERROR) std::fputs(text, stderr);
        }, nullptr);
    }

    ~Engine() {
        unload();
        llama_backend_free();
    }

    void unload() {
        progress.stop();
        templates.reset();
        spec.reset();
        spec_init.reset();
        prompt_tokens.clear();
        last_token = LLAMA_TOKEN_NULL;
        next_position = 0;
        if (vision != nullptr) {
            mtmd_free(vision);
            vision = nullptr;
        }
        if (context != nullptr) {
            llama_free(context);
            context = nullptr;
        }
        if (model != nullptr) {
            llama_model_free(model);
            model = nullptr;
        }
    }
};

char * copy_string(const std::string & value) {
    auto * result = static_cast<char *>(std::malloc(value.size() + 1));
    if (result == nullptr) return nullptr;
    std::memcpy(result, value.data(), value.size());
    result[value.size()] = '\0';
    return result;
}

void set_string(char ** target, const std::string & value) {
    if (target != nullptr) *target = copy_string(value);
}

Engine & engine(void * instance) {
    if (instance == nullptr) throw std::invalid_argument("核心实例为空");
    return *static_cast<Engine *>(instance);
}

const common_json & required(const common_json & object, const char * key) {
    if (!object.contains(key)) throw std::invalid_argument(std::string("缺少字段: ") + key);
    return object.at(key);
}

std::string string_value(const common_json & object, const char * key, const std::string & fallback = {}) {
    return object.contains(key) && !object.at(key).is_null()
            ? object.at(key).get<std::string>() : fallback;
}

int32_t int_value(const common_json & object, const char * key, int32_t fallback) {
    return object.contains(key) ? object.at(key).get<int32_t>() : fallback;
}

float float_value(const common_json & object, const char * key, float fallback) {
    return object.contains(key) ? object.at(key).get<float>() : fallback;
}

// Loading and planning must use the same parameters; only allocation mode differs.
llama_context_params context_parameters(const common_json & request, PrefillProgress & progress) {
    llama_context_params params = llama_context_default_params();
    const std::string spec_type = string_value(request, "specType");
    const bool speculative = !spec_type.empty() && spec_type != "none";
    auto integer = [&](const char * key, int64_t minimum) {
        const auto & value = required(request, key);
        if (!value.is_number_integer()) throw std::invalid_argument(std::string(key) + " 必须是整数");
        const int64_t number = value.get<int64_t>();
        if (number < minimum || number > INT32_MAX) {
            throw std::invalid_argument(std::string(key) + " 超出当前核心整型参数范围: "
                    + std::to_string(minimum) + ".." + std::to_string(INT32_MAX));
        }
        return static_cast<int32_t>(number);
    };
    params.n_ctx = static_cast<uint32_t>(integer("contextSize", 0));
    params.n_batch = static_cast<uint32_t>(integer("batchSize", 1));
    // 推测解码一次批次需容纳 id_last + 最多 3 个草稿 token。
    if (speculative) params.n_batch = std::max<int32_t>(params.n_batch, 4);
    params.n_ubatch = params.n_batch;
    // 关键：官方 common_context_params_to_llama 对推测解码设 n_rs_seq=draft.n_max。
    // MTP 的 partial acceptance 依赖 KV cache 预留可删除 sequence slot 做位置回退；
    // n_rs_seq=0 时 seq_rm 无法回退，target logits 与 draft 错位 → 输出 XML 乱码。
    if (speculative) params.n_rs_seq = 3;
    // 关键：推测解码要在同一批次里取 draft+1 行 logits。留默认值（=n_batch 的上游默认）
    // 时 balloc 只按每 seq 最后一行分配 output，sample_and_accept_n 取 idx=0..n 会拿到
    // NULL → common_sampler::set_logits 断言 → SIGABRT。必须显式按上游示例设置上限。
    if (speculative) {
        const auto limits = common_speculative_get_output_limits(
                static_cast<int32_t>(params.n_batch), 1, /* n_draft = */ 3);
        params.n_outputs_max = static_cast<uint32_t>(limits.total);
        params.n_outputs_max_per_seq = static_cast<uint32_t>(limits.per_seq);
        LC_LOG("context_parameters: speculative n_batch=%u n_outputs_max=%d n_outputs_max_per_seq=%d",
               params.n_batch, limits.total, limits.per_seq);
    }
    params.n_threads = integer("threads", 1);
    params.n_threads_batch = params.n_threads;
    params.cb_eval_graph = PrefillProgress::Graph::begin;
    params.cb_eval = PrefillProgress::Graph::eval;
    params.cb_eval_user_data = &progress.llm;
    params.abort_callback = PrefillProgress::should_abort;
    params.abort_callback_data = &progress;
    return params;
}

mtmd_context_params vision_parameters(int threads, PrefillProgress & progress) {
    mtmd_context_params params = mtmd_context_params_default();
    params.use_gpu = false;
    params.n_threads = threads;
    params.warmup = false;
    params.cb_eval_graph = PrefillProgress::Graph::begin;
    params.cb_eval = PrefillProgress::Graph::eval;
    params.cb_eval_user_data = &progress.vision;
    return params;
}

bool bool_value(const common_json & object, const char * key, bool fallback) {
    return object.contains(key) ? object.at(key).get<bool>() : fallback;
}

std::vector<std::string> string_array(const common_json & object, const char * key) {
    std::vector<std::string> result;
    if (!object.contains(key) || object.at(key).is_null()) return result;
    const common_json & values = object.at(key);
    if (values.is_string()) {
        result.push_back(values.get<std::string>());
        return result;
    }
    if (!values.is_array()) throw std::invalid_argument(std::string(key) + " 必须是字符串或字符串数组");
    for (size_t i = 0; i < values.size(); i++) result.push_back(values.at(i).get<std::string>());
    return result;
}

common_json spec_types_json(const std::vector<common_speculative_type> & types) {
    common_json result = common_json::array();
    for (common_speculative_type type : types) {
        if (type != COMMON_SPECULATIVE_TYPE_NONE) result.push_back(common_speculative_type_to_str(type));
    }
    return result;
}

// 主模型内置 MTP 是否真正可用：n_layer_nextn>0 只表示元数据声明了 MTP 层，
// 量化/拆分 GGUF 可能没有把 nextn 权重打进去（llama.cpp 会以 TENSOR_SKIP 加载）。
// 此时上报 MTP 会在 graph_mtp 构建时触发 GGML_ASSERT 直接 abort。
// 与上游 common_speculative_types_from_gguf 一致，直接验证 eh_proj 张量存在。
bool model_mtp_tensors_present(const std::string & model_path) {
    if (model_path.empty()) return false;
    gguf_init_params gguf_params = {/* .no_alloc = */ true, /* .ctx = */ nullptr};
    gguf_context_ptr gguf(gguf_init_from_file(model_path.c_str(), gguf_params));
    if (!gguf) return false;
    const int64_t arch_id = gguf_find_key(gguf.get(), "general.architecture");
    if (arch_id < 0 || gguf_get_kv_type(gguf.get(), arch_id) != GGUF_TYPE_STRING) return false;
    const std::string arch = gguf_get_val_str(gguf.get(), arch_id);
    const int64_t block_count_id = gguf_find_key(gguf.get(), (arch + ".block_count").c_str());
    if (block_count_id < 0) return false;
    const uint32_t block_count = gguf_get_val_u32(gguf.get(), block_count_id);
    if (block_count == 0) return false;
    // MTP 块是最后一块，索引 block_count-1，与上游 common_speculative_types_from_gguf 一致。
    const std::string tensor = "blk." + std::to_string(block_count - 1) + ".nextn.eh_proj.weight";
    return gguf_find_tensor(gguf.get(), tensor.c_str()) >= 0;
}

// 探测可用草稿模式：目标模型内置 MTP 层 + 草稿 GGUF 元数据声明的类型。
// loaded 非空时直接复用已加载的模型。冷启动时 load_model 已经完整读取过主模型
// GGUF，再以 no_alloc 打开一遍等于重复解析整个张量头，是纯开销；只有预加载
// 估算（没有已加载模型）才走文件探测路径。
common_json detect_spec_types(const std::string & model_path, const std::string & draft_path,
                              llama_model * loaded = nullptr) {
    std::vector<common_speculative_type> types;
    if (loaded != nullptr) {
        if (llama_model_n_layer_nextn(loaded) > 0 && model_mtp_tensors_present(model_path)) {
            types.push_back(COMMON_SPECULATIVE_TYPE_DRAFT_MTP);
        }
    } else if (!model_path.empty()) {
        llama_model_params params = llama_model_default_params();
        params.no_alloc = true;
        params.load_mode = LLAMA_LOAD_MODE_NONE;
        owned<llama_model, llama_model_free> model(
                llama_model_load_from_file(model_path.c_str(), params), llama_model_free);
        if (model && llama_model_n_layer_nextn(model.get()) > 0 && model_mtp_tensors_present(model_path)) {
            types.push_back(COMMON_SPECULATIVE_TYPE_DRAFT_MTP);
        }
    }
    if (!draft_path.empty()) {
        for (common_speculative_type type : common_speculative_types_from_gguf(draft_path)) {
            if (std::find(types.begin(), types.end(), type) == types.end()) types.push_back(type);
        }
    }
    return spec_types_json(types);
}

int evaluate_text(Engine & runtime, const std::string & prompt) {
    runtime.progress.preparing("context_prepare");
    const llama_vocab * vocab = llama_model_get_vocab(runtime.model);
    std::vector<llama_token> tokens = common_tokenize(vocab, prompt, true, true);
    if (tokens.empty()) throw std::runtime_error("提示词分词结果为空");
    if (runtime.spec) {
        // 推测解码由 generate_speculative 按上游方式评估提示词（llama_process +
        // common_speculative_process），这里只分词，避免双重评估导致 MTP 状态错位。
        runtime.prompt_tokens = tokens;
        return static_cast<int>(tokens.size());
    }
    runtime.progress.context.total = static_cast<int64_t>(tokens.size());
    runtime.progress.select_chunk(false, tokens.size());
    size_t offset = 0;
    while (offset < tokens.size()) {
        int32_t count = static_cast<int32_t>(std::min<size_t>(runtime.batch_size, tokens.size() - offset));
        llama_batch batch = llama_batch_get_one(tokens.data() + offset, count);
        if (llama_decode(runtime.context, batch) != 0) throw std::runtime_error("llama_decode 提示词失败");
        offset += static_cast<size_t>(count);
        runtime.progress.finish_chunk();
    }
    return static_cast<int>(tokens.size());
}

int evaluate_media(Engine & runtime, const std::string & prompt, const std::vector<std::string> & paths) {
    if (runtime.vision == nullptr) throw std::runtime_error("请求包含图片，但当前模型没有加载 MMPROJ");
    runtime.progress.preparing("image_prepare");
    std::vector<mtmd_bitmap *> bitmaps;
    std::vector<mtmd_helper_video *> videos;
    mtmd_helper_init_opt options = mtmd_helper_init_opt_default();
    try {
        for (const std::string & path : paths) {
            runtime.progress.check_cancelled();
            mtmd_helper_bitmap_wrapper media = mtmd_helper_bitmap_init_from_file(
                    runtime.vision, path.c_str(), false, options);
            if (media.bitmap == nullptr) throw std::runtime_error("MTMD 无法解码图片: " + path);
            bitmaps.push_back(media.bitmap);
            if (media.video_ctx != nullptr) videos.push_back(media.video_ctx);
        }
        owned<mtmd_input_chunks, mtmd_input_chunks_free> chunks(mtmd_input_chunks_init(), mtmd_input_chunks_free);
        mtmd_input_text text{prompt.data(), prompt.size(), true, true};
        std::vector<const mtmd_bitmap *> pointers(bitmaps.begin(), bitmaps.end());
        int32_t tokenized = mtmd_tokenize(runtime.vision, chunks.get(), &text, pointers.data(), pointers.size());
        if (tokenized != 0) {
            throw std::runtime_error("MTMD 提示词与图片分词失败，错误码 " + std::to_string(tokenized));
        }
        // Same semantics as mtmd_helper_eval_chunks, unrolled for per-chunk progress.
        size_t chunk_count = mtmd_input_chunks_size(chunks.get());
        for (size_t i = 0; i < chunk_count; i++) {
            const mtmd_input_chunk * chunk = mtmd_input_chunks_get(chunks.get(), i);
            if (mtmd_input_chunk_get_type(chunk) == MTMD_INPUT_CHUNK_TYPE_TEXT) {
                runtime.progress.context.total += mtmd_input_chunk_get_n_tokens(chunk);
            } else {
                runtime.progress.image.total += mtmd_input_chunk_get_n_tokens(chunk);
            }
        }
        runtime.progress.image_context.total = runtime.progress.image.total;
        llama_pos position = 0;
        for (size_t i = 0; i < chunk_count; i++) {
            const mtmd_input_chunk * chunk = mtmd_input_chunks_get(chunks.get(), i);
            runtime.progress.select_chunk(mtmd_input_chunk_get_type(chunk) != MTMD_INPUT_CHUNK_TYPE_TEXT,
                    mtmd_input_chunk_get_n_tokens(chunk));
            bool chunk_logits_last = (i == chunk_count - 1);
            int32_t evaluated = mtmd_helper_eval_chunk_single(runtime.vision, runtime.context, chunk,
                    position, 0, runtime.batch_size, chunk_logits_last, &position);
            if (evaluated != 0) {
                throw std::runtime_error("MTMD 图片编码或 llama_decode 失败，错误码 " + std::to_string(evaluated));
            }
            runtime.progress.finish_chunk();
        }
        int count = static_cast<int>(mtmd_helper_get_n_tokens(chunks.get()));
        for (mtmd_bitmap * bitmap : bitmaps) mtmd_bitmap_free(bitmap);
        for (mtmd_helper_video * video : videos) mtmd_helper_video_free(video);
        return count;
    } catch (...) {
        for (mtmd_bitmap * bitmap : bitmaps) mtmd_bitmap_free(bitmap);
        for (mtmd_helper_video * video : videos) mtmd_helper_video_free(video);
        throw;
    }
}

common_chat_params format_chat(Engine & runtime, const common_json & request) {
    common_chat_templates_inputs inputs;
    inputs.messages = common_chat_msgs_parse_oaicompat(required(request, "messages"));
    if (request.contains("tools") && request.at("tools").is_array()) {
        inputs.tools = common_chat_tools_parse_oaicompat(request.at("tools"));
    }
    const common_json tool_choice = request.contains("tool_choice") && request.at("tool_choice").is_string()
            ? common_json(string_value(request, "tool_choice", "auto"))
            : (request.contains("tool_choice") ? request.at("tool_choice") : common_json("auto"));
    inputs.tool_choice = common_chat_tool_choice_parse_oaicompat(tool_choice, inputs.tools);
    inputs.parallel_tool_calls = bool_value(request, "parallel_tool_calls", false);
    inputs.add_generation_prompt = bool_value(request, "add_generation_prompt", true);
    inputs.enable_thinking = bool_value(request, "enable_thinking", true);
    inputs.reasoning_format = common_reasoning_format_from_name(
            string_value(request, "reasoning_format", "none"));
    inputs.grammar = string_value(request, "grammar");
    if (request.contains("response_format")) {
        const common_json & response_format = request.at("response_format");
        std::string type = string_value(response_format, "type");
        if (type == "json_schema") {
            const common_json & wrapper = required(response_format, "json_schema");
            inputs.json_schema = required(wrapper, "schema").dump();
        } else if (type == "json_object") {
            inputs.json_schema = response_format.contains("schema")
                    ? response_format.at("schema").dump() : common_json::object().dump();
        } else if (!type.empty() && type != "text") {
            throw std::invalid_argument("不支持的 response_format.type: " + type);
        }
    }
    if (request.contains("chat_template_kwargs")) {
        for (const auto & item : request.at("chat_template_kwargs").items()) {
            inputs.chat_template_kwargs[item.key()] = item.value().dump();
        }
    }
    return common_chat_templates_apply(runtime.templates.get(), inputs);
}

common_params_sampling sampling_params(Engine & runtime, const common_json & request,
                                       const common_chat_params * chat) {
    common_params_sampling params;
    params.seed = static_cast<uint32_t>(int_value(request, "seed", LLAMA_DEFAULT_SEED));
    params.top_k = int_value(request, "top_k", 40);
    params.top_p = float_value(request, "top_p", 0.95f);
    params.min_p = float_value(request, "min_p", 0.05f);
    params.temp = float_value(request, "temperature", 0.7f);
    params.penalty_repeat = float_value(request, "repeat_penalty", 1.0f);
    params.penalty_freq = float_value(request, "frequency_penalty", 0.0f);
    params.penalty_present = float_value(request, "presence_penalty", 0.0f);
    if (chat != nullptr && !chat->grammar.empty()) {
        params.grammar = {COMMON_GRAMMAR_TYPE_TOOL_CALLS, chat->grammar};
        params.grammar_lazy = chat->grammar_lazy;
        const llama_vocab * vocab = llama_model_get_vocab(runtime.model);
        for (const std::string & value : chat->preserved_tokens) {
            std::vector<llama_token> ids = common_tokenize(vocab, value, false, true);
            if (ids.size() == 1) params.preserved_tokens.insert(ids[0]);
        }
        for (common_grammar_trigger trigger : chat->grammar_triggers) {
            if (trigger.type == COMMON_GRAMMAR_TRIGGER_TYPE_WORD) {
                std::vector<llama_token> ids = common_tokenize(vocab, trigger.value, false, true);
                if (ids.size() == 1) {
                    trigger.type = COMMON_GRAMMAR_TRIGGER_TYPE_TOKEN;
                    trigger.token = ids[0];
                }
            }
            params.grammar_triggers.push_back(std::move(trigger));
        }
        params.generation_prompt = chat->generation_prompt;
    } else {
        std::string grammar = string_value(request, "grammar");
        if (!grammar.empty()) params.grammar = {COMMON_GRAMMAR_TYPE_USER, std::move(grammar)};
    }
    return params;
}

struct RequestCancelled : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// One parser for partial events and the final message. No template parsing in the APK.
struct OutputStream {
    common_chat_parser_params parser;
    common_chat_msg message;
    std::vector<std::string> tool_ids;
    localcore_token_callback callback;
    void * user_data;
    bool chat;
    bool events;
    size_t consumed = 0;

    OutputStream(const common_chat_params * params, localcore_token_callback cb, void * data, bool json_events)
        : callback(cb), user_data(data), chat(params != nullptr), events(json_events) {
        if (params != nullptr) {
            parser = common_chat_parser_params(*params);
            if (!params->parser.empty()) parser.parser = params->parser;
        }
    }

    void send(const std::string & value) {
        if (callback != nullptr && !value.empty() && callback(value.data(), value.size(), user_data) == 0) {
            throw RequestCancelled("Response consumer disconnected or cancelled");
        }
    }

    void update(const std::string & text, bool partial) {
        common_chat_msg next;
        if (chat) {
            next = common_chat_parse(common_chat_input(text), partial, parser);
            next.set_tool_call_ids(tool_ids, [] {
                static std::atomic<uint64_t> serial{0};
                return "call_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
                        + "_" + std::to_string(serial.fetch_add(1));
            });
        } else {
            next.content = text;
        }
        next.role = "assistant";
        for (const auto & diff : common_chat_msg_diff::compute_diffs(message, next)) {
            if (!events) {
                send(diff.content_delta);
                continue;
            }
            common_json delta = common_json::object();
            if (!diff.content_delta.empty()) delta["content"] = diff.content_delta;
            if (!diff.reasoning_content_delta.empty()) delta["reasoning_content"] = diff.reasoning_content_delta;
            if (diff.tool_call_index != std::string::npos) {
                size_t index = diff.tool_call_index;
                const auto & tool = next.tool_calls.at(index);
                common_json function = common_json::object();
                size_t previous_name = index < message.tool_calls.size() ? message.tool_calls[index].name.size() : 0;
                if (tool.name.size() > previous_name) function["name"] = tool.name.substr(previous_name);
                if (!diff.tool_call_delta.arguments.empty()) function["arguments"] = diff.tool_call_delta.arguments;
                common_json call = {{"index", index}, {"function", function}};
                if (index >= message.tool_calls.size()) {
                    call["id"] = tool.id;
                    call["type"] = "function";
                }
                delta["tool_calls"] = common_json::array({call});
            }
            if (!delta.empty()) send(delta.dump());
        }
        message = std::move(next);
        consumed = text.size();
    }
};

// Hold only an unfinished UTF-8 codepoint and a possible stop-string prefix.
size_t safe_output_end(const std::string & text, const std::vector<std::string> & stops, bool final) {
    size_t end = text.size();
    if (!final) {
        for (const auto & stop : stops) {
            for (size_t n = 1; n < stop.size() && n <= text.size(); ++n) {
                if (text.compare(text.size() - n, n, stop, 0, n) == 0) end = std::min(end, text.size() - n);
            }
        }
    }
    size_t offset = 0;
    std::string_view prefix(text.data(), end);
    while (offset < end) {
        auto codepoint = common_parse_utf8_codepoint(prefix, offset);
        if (codepoint.status == utf8_parse_result::INVALID) throw std::runtime_error("Invalid UTF-8 in core output");
        if (codepoint.status == utf8_parse_result::INCOMPLETE) {
            if (final) throw std::runtime_error("Generation ended with an incomplete UTF-8 character");
            return offset;
        }
        offset += codepoint.bytes_consumed;
    }
    return end;
}

// 缓冲已接受的 token，逐 token 做 UTF-8 边界、stop 字符串与流式输出处理，
// 与逐 token 路径共用同一套 OutputStream 语义。
bool emit_spec_token(llama_token token, const llama_vocab * vocab,
                     std::string & output, const std::vector<std::string> & stops,
                     OutputStream & stream, int & completion_tokens, std::string & finish_reason) {
    if (llama_vocab_is_eog(vocab, token)) {
        finish_reason = "stop";
        return false;
    }
    output += common_token_to_piece(vocab, token, true);
    completion_tokens++;
    for (const auto & stop : stops) {
        if (!stop.empty()) {
            const size_t at = output.find(stop);
            if (at != std::string::npos) {
                output.resize(at);
                finish_reason = "stop";
                return false;
            }
        }
    }
    size_t end = safe_output_end(output, stops, false);
    if (end > stream.consumed) stream.update(output.substr(0, end), true);
    return true;
}

std::string generate_speculative(Engine & runtime, common_params_sampling & params,
                                 int32_t max_tokens, const std::vector<std::string> & stops,
                                 int & completion_tokens, OutputStream & stream, std::string & finish_reason) {
    const llama_vocab * vocab = llama_model_get_vocab(runtime.model);
    common_sampler_ptr sampler(common_sampler_init(runtime.model, params));
    if (!sampler) throw std::runtime_error("Sampler initialization failed");
    const llama_seq_id seq = 0;
    const llama_tokens & prompt = runtime.prompt_tokens;
    if (prompt.empty()) throw std::runtime_error("推测解码缺少提示词 token");

    // 按上游 speculative-simple 流程评估提示词：末尾 token 单独留给首个 decode，
    // 且必须用 llama_process(DECODE) 让 MTP 拿到目标模型正确的 hidden-state 行。
    runtime.progress.preparing("context_prepare");
    // 末尾 token 留给首个 decode，不计入预填充，与上游提示词批次一致。
    runtime.progress.context.total = static_cast<int64_t>(prompt.size() - 1);
    runtime.progress.select_chunk(false, prompt.size() - 1);
    common_batch batch_prompt(runtime.context);
    for (size_t i = 0; i + 1 < prompt.size(); ++i) batch_prompt.add(prompt[i], static_cast<llama_pos>(i), seq, false);
    if (batch_prompt.size() > 0) {
        if (llama_process(runtime.context, LLAMA_PROCESS_TYPE_DECODE, batch_prompt.get()) < 0) {
            throw std::runtime_error("推测解码提示词评估失败");
        }
        if (!common_speculative_process(runtime.spec.get(), batch_prompt)) {
            throw std::runtime_error("推测解码提示词处理失败");
        }
        runtime.progress.finish_chunk();
    }
    llama_tokens prompt_tgt(prompt.begin(), prompt.end() - 1);
    common_speculative_begin(runtime.spec.get(), seq, prompt_tgt);

    llama_token id_last = prompt.back();
    llama_pos n_past = static_cast<llama_pos>(prompt.size() - 1);
    common_batch batch_tgt(runtime.context);
    llama_tokens draft;
    common_prompt_checkpoint ckpt;
    const bool use_ckpt = common_context_can_seq_rm(runtime.context) == COMMON_CONTEXT_SEQ_RM_TYPE_FULL;
    llama_context * draft_context = runtime.spec_init ? runtime.spec_init->context() : nullptr;
    const bool use_ckpt_dft = draft_context != nullptr
            && common_context_can_seq_rm(draft_context) == COMMON_CONTEXT_SEQ_RM_TYPE_FULL;

    std::string output;
    completion_tokens = 0;
    finish_reason = "length";
    int32_t emitted = 0;
    while (max_tokens < 0 || emitted < max_tokens) {
        runtime.progress.check_cancelled();
        if (draft.empty()) {
            ckpt.update_pos(prompt_tgt.size(),
                    llama_memory_seq_pos_min(llama_get_memory(runtime.context), seq),
                    llama_memory_seq_pos_max(llama_get_memory(runtime.context), seq));
            // 官方 speculative-simple：草稿生成前保存 draft context 检查点，
            // 验证批次前再恢复，保证 MTP KV 位置与 hidden-state 对齐。
            if (use_ckpt_dft) ckpt.update_dft(draft_context, seq, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY);
            int n_draft_max = static_cast<int>(llama_n_ctx(runtime.context)) - static_cast<int>(n_past) - 2;
            if (max_tokens >= 0) n_draft_max = std::min(n_draft_max, max_tokens - emitted - 1);
            n_draft_max = std::max(n_draft_max, 0);
            common_speculative_get_draft_params(runtime.spec.get(), seq) = {
                    /* .drafting = */ true,
                    /* .n_max    = */ n_draft_max,
                    /* .pos0     = */ n_past,
                    /* .id_last  = */ id_last,
                    /* .prompt   = */ &prompt_tgt,
                    /* .result   = */ &draft,
            };
            common_speculative_draft(runtime.spec.get());
            if (!draft.empty() && use_ckpt) ckpt.update_tgt(runtime.context, seq, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY);
            LC_LOG("speculative: draft=%zu n_past=%d id_last=%d", draft.size(), static_cast<int>(n_past), static_cast<int>(id_last));
            // 恢复草稿检查点后再清理验证区，与官方对齐。
            if (draft_context != nullptr) {
                if (use_ckpt_dft && !ckpt.load_dft(draft_context, seq, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY)) {
                    throw std::runtime_error("草稿检查点恢复失败");
                }
                llama_memory_seq_rm(llama_get_memory(draft_context), seq, ckpt.pos_max + 1, -1);
            }
        } else if (use_ckpt) {
            // 复用上一轮部分接受的草稿时，检查点必须有效。
            if (ckpt.empty()) throw std::runtime_error("草稿复用时检查点为空");
        }
        batch_tgt.clear();
        batch_tgt.add(id_last, n_past++, seq, true);
        for (size_t i = 0; i < draft.size(); ++i) batch_tgt.add(draft[i], n_past + static_cast<llama_pos>(i), seq, true);
        // llama_process 正数只是警告（如无 KV slot），上游 speculative-simple 同样
        // 不因其非零就中止；-1 及以下才是致命错误。
        if (llama_process(runtime.context, LLAMA_PROCESS_TYPE_DECODE, batch_tgt.get()) < 0) {
            throw std::runtime_error("推测解码目标模型评估失败");
        }
        if (!common_speculative_process(runtime.spec.get(), batch_tgt)) {
            throw std::runtime_error("推测解码批次处理失败");
        }
        common_sampler_ptr saved;
        if (use_ckpt) saved.reset(common_sampler_clone(sampler.get()));
        const size_t drafted = draft.size();
        // 采样需要 idx=0..draft.size() 每一行 logits；缺行时上游 set_logits 直接断言 abort，
        // 这里先探测并给出可读错误，避免进程被 SIGABRT 打死。
        for (size_t probe = 0; probe <= draft.size(); ++probe) {
            if (llama_get_logits_ith(runtime.context, static_cast<int32_t>(probe)) == nullptr) {
                LC_ERR("speculative: 缺少第 %zu 行 logits (draft=%zu, n_past=%d, batch=%zu)",
                       probe, draft.size(), static_cast<int>(n_past), batch_tgt.size());
                throw std::runtime_error("推测解码缺少第 " + std::to_string(probe) + " 行 logits（draft="
                        + std::to_string(draft.size()) + "）：上下文输出行数不足，需按上游设置 n_outputs_max");
            }
        }
        std::vector<llama_token> ids = common_sampler_sample_and_accept_n(sampler.get(), runtime.context, draft);
        if (ids.empty()) throw std::runtime_error("推测解码采样结果为空");
        if (use_ckpt && ids.size() - 1 < drafted) {
            draft = ids;
            if (!ckpt.load_tgt(runtime.context, seq, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY)) {
                throw std::runtime_error("推测解码检查点恢复失败");
            }
            llama_memory_seq_rm(llama_get_memory(runtime.context), seq, ckpt.pos_max + 1, -1);
            if (draft_context != nullptr) {
                if (!ckpt.load_dft(draft_context, seq, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY)) {
                    throw std::runtime_error("草稿检查点恢复失败");
                }
                llama_memory_seq_rm(llama_get_memory(draft_context), seq, ckpt.pos_max + 1, -1);
            }
            prompt_tgt.resize(ckpt.n_tokens);
            sampler = std::move(saved);
            n_past = static_cast<llama_pos>(prompt_tgt.size());
            continue;
        }
        common_speculative_accept(runtime.spec.get(), seq, static_cast<uint16_t>(ids.size() - 1));
        n_past += static_cast<llama_pos>(ids.size() - 1);
        for (size_t i = 0; i < ids.size(); ++i) {
            prompt_tgt.push_back(id_last);
            id_last = ids[i];
            if (!emit_spec_token(id_last, vocab, output, stops, stream, completion_tokens, finish_reason)) break;
            emitted++;
            if (max_tokens >= 0 && emitted >= max_tokens) break;
        }
        draft.clear();
        llama_memory_seq_rm(llama_get_memory(runtime.context), seq, n_past, -1);
        if (draft_context != nullptr) llama_memory_seq_rm(llama_get_memory(draft_context), seq, n_past, -1);
        if (finish_reason == "stop" || (max_tokens >= 0 && emitted >= max_tokens)) break;
    }
    safe_output_end(output, stops, true);
    runtime.progress.check_cancelled();
    stream.update(output, false);
    if (finish_reason == "stop" && !stream.message.tool_calls.empty()) finish_reason = "tool_calls";
    return output;
}

std::string generate(Engine & runtime, common_params_sampling & params,
                     int32_t max_tokens, const std::vector<std::string> & stops,
                     int & completion_tokens, OutputStream & stream, std::string & finish_reason) {
    owned<common_sampler, common_sampler_free> sampler(
            common_sampler_init(runtime.model, params), common_sampler_free);
    if (!sampler) throw std::runtime_error("Sampler initialization failed");
    const llama_vocab * vocab = llama_model_get_vocab(runtime.model);
    std::string output;
    completion_tokens = 0;
    finish_reason = "length";
    for (int32_t i = 0; max_tokens < 0 || i < max_tokens; i++) {
        if (runtime.cancelled.load(std::memory_order_relaxed)) throw RequestCancelled("Inference cancelled");
        llama_token token = common_sampler_sample(sampler.get(), runtime.context, -1);
        common_sampler_accept(sampler.get(), token, true);
        if (llama_vocab_is_eog(vocab, token)) { finish_reason = "stop"; break; }
        output += common_token_to_piece(vocab, token, true);
        completion_tokens++;
        size_t stop_at = std::string::npos;
        for (const auto & stop : stops) {
            if (!stop.empty()) stop_at = std::min(stop_at, output.find(stop));
        }
        if (stop_at != std::string::npos) {
            output.resize(stop_at);
            finish_reason = "stop";
            break;
        }
        size_t end = safe_output_end(output, stops, false);
        if (end > stream.consumed) stream.update(output.substr(0, end), true);
        if (max_tokens >= 0 && i + 1 == max_tokens) break;
        llama_batch batch = llama_batch_get_one(&token, 1);
        if (llama_decode(runtime.context, batch) != 0) throw std::runtime_error("llama_decode failed during generation");
    }
    safe_output_end(output, stops, true);
    runtime.progress.check_cancelled();
    stream.update(output, false);
    if (finish_reason == "stop" && !stream.message.tool_calls.empty()) finish_reason = "tool_calls";
    return output;
}

common_json make_result(int prompt_tokens, int completion_tokens, const std::string & text,
                        const common_chat_msg * message) {
    common_json result = common_json::object({
            {"promptTokens", prompt_tokens},
            {"completionTokens", completion_tokens},
            {"text", text},
            {"structured", message != nullptr},
    });
    result["message"] = message == nullptr ? common_json(nullptr) : message->to_json_oaicompat();
    return result;
}

} // namespace

extern "C" LOCALCORE_EXPORT uint32_t localcore_core_abi_version(void) {
    return LOCALCORE_CORE_ABI_VERSION;
}

extern "C" LOCALCORE_EXPORT const char * localcore_core_version(void) {
    return LOCALCORE_CORE_VERSION "/llama.cpp-" LOCALCORE_LLAMA_VERSION;
}

extern "C" LOCALCORE_EXPORT void * localcore_core_create(char ** error) {
    try {
        if (error != nullptr) *error = nullptr;
        return new Engine();
    } catch (const std::exception & failure) {
        set_string(error, failure.what());
        return nullptr;
    }
}

extern "C" LOCALCORE_EXPORT void localcore_core_destroy(void * instance) {
    delete static_cast<Engine *>(instance);
}

extern "C" LOCALCORE_EXPORT int localcore_core_load_model(
        void * instance, const char * request_json, char ** result_json, char ** error) {
    try {
        Engine & runtime = engine(instance);
        std::lock_guard<std::mutex> lock(runtime.operation);
        runtime.cancelled.store(false, std::memory_order_relaxed);
        common_json request = common_json::parse(request_json == nullptr ? "" : request_json);
        runtime.unload();
        std::string model_path = required(request, "modelPath").get<std::string>();
        std::string draft_path = string_value(request, "draftPath");
        // MTP 权重必须在主模型加载时就读入（ml.load_mtp=true），否则 nextn 层
        // 以 TENSOR_SKIP 跳过，后续建 MTP context 会在 graph_mtp 断言崩溃。
        // 需与下方默认启用逻辑用同一份 spec_type，不能分两次判断。
        std::string spec_type = string_value(request, "specType");
        if (!request.contains("specType")) {
            // 默认启用：先看内置 MTP 权重，再看配对的草稿 GGUF 声明的类型。
            if (model_mtp_tensors_present(model_path)) {
                spec_type = common_speculative_type_to_str(COMMON_SPECULATIVE_TYPE_DRAFT_MTP);
            } else if (!draft_path.empty()) {
                auto draft_types = common_speculative_types_from_gguf(draft_path);
                if (!draft_types.empty()) spec_type = common_speculative_type_to_str(draft_types.front());
            }
        }
        llama_model_params model_params = llama_model_default_params();
        model_params.load_mtp = (spec_type == common_speculative_type_to_str(COMMON_SPECULATIVE_TYPE_DRAFT_MTP));
        // PLE（per-layer embedding 表）作为额外 GGUF 分片加载，由配对按钮写入 plePath。
        // 第二片走 mmap + lazy AUTO，按行从文件读，不驻留主机内存；主权重正常加载。
        const std::string ple_path = string_value(request, "plePath");
        std::vector<std::string> model_paths = { model_path };
        if (!ple_path.empty()) model_paths.push_back(ple_path);
        std::vector<const char *> c_paths;
        c_paths.reserve(model_paths.size());
        for (const auto & item : model_paths) c_paths.push_back(item.c_str());
        runtime.model = llama_model_load_from_splits(c_paths.data(), c_paths.size(), model_params);
        if (runtime.model == nullptr) throw std::runtime_error("llama.cpp 无法加载模型: " + model_path);
        llama_context_params context_params = context_parameters(request, runtime.progress);
        runtime.batch_size = static_cast<int32_t>(context_params.n_batch);
        runtime.context = llama_init_from_model(runtime.model, context_params);
        if (runtime.context == nullptr) throw std::runtime_error("llama.cpp 无法创建推理上下文");
        std::string mmproj_path = string_value(request, "mmprojPath");
        if (!mmproj_path.empty()) {
            mtmd_context_params mtmd_params = vision_parameters(context_params.n_threads, runtime.progress);
            runtime.vision = mtmd_init_from_file(mmproj_path.c_str(), runtime.model, mtmd_params);
            if (runtime.vision == nullptr) throw std::runtime_error("MTMD 无法加载 MMPROJ: " + mmproj_path);
            if (!mtmd_support_vision(runtime.vision)) throw std::runtime_error("MMPROJ 不支持图片输入");
        }
        runtime.templates = common_chat_templates_init(
                runtime.model, string_value(request, "chatTemplate"));
        // 复用刚加载好的 runtime.model 校验探测结果；spec_type 已在加载前定好。
        common_json detected = detect_spec_types(model_path, draft_path, runtime.model);
        bool spec_ready = false;
        if (!spec_type.empty() && spec_type != "none") {
            const auto requested = common_speculative_types_from_names({spec_type});
            if (requested.empty() || requested.front() == COMMON_SPECULATIVE_TYPE_NONE) {
                throw std::runtime_error("未知草稿模式: " + spec_type);
            }
            bool supported = false;
            for (const auto & item : detected) {
                if (item.get<std::string>() == spec_type) { supported = true; break; }
            }
            if (!supported) throw std::runtime_error("模型不支持草稿模式: " + spec_type);
            common_params spec_params;
            spec_params.n_ctx = static_cast<int32_t>(context_params.n_ctx);
            spec_params.n_batch = static_cast<int32_t>(context_params.n_batch);
            spec_params.n_ubatch = static_cast<int32_t>(context_params.n_ubatch);
            spec_params.n_parallel = 1;
            spec_params.cpuparams.n_threads = context_params.n_threads;
            spec_params.cpuparams_batch.n_threads = context_params.n_threads_batch;
            spec_params.speculative.types = requested;
            if (!draft_path.empty()) spec_params.speculative.draft.mparams.path = draft_path;
            spec_params.speculative.draft.n_max = 3;
            runtime.spec_init = common_speculative_init_from_params(spec_params, runtime.model, runtime.context);
            llama_context * draft_context = runtime.spec_init ? runtime.spec_init->context() : nullptr;
            if (draft_context == nullptr) throw std::runtime_error("草稿模型初始化失败: " + spec_type);
            if (!draft_path.empty() && !common_speculative_are_compatible(runtime.model, llama_get_model(draft_context))) {
                throw std::runtime_error("草稿模型与主模型词表不兼容");
            }
            spec_params.speculative.draft.ctx_tgt = runtime.context;
            spec_params.speculative.draft.ctx_dft = draft_context;
            runtime.spec.reset(common_speculative_init(spec_params.speculative, 1));
            if (!runtime.spec) throw std::runtime_error("推测解码初始化失败: " + spec_type);
            spec_ready = true;
        }
        LC_LOG("load_model: model=%s ple=%s spec=%s n_ctx=%u n_batch=%u n_ubatch=%u mtp=%d vision=%d",
               model_path.c_str(), ple_path.empty() ? "-" : ple_path.c_str(),
               spec_ready ? spec_type.c_str() : "none",
               llama_n_ctx(runtime.context), llama_n_batch(runtime.context), llama_n_ubatch(runtime.context),
               (int) model_params.load_mtp, (int) (runtime.vision != nullptr));
        common_json result = common_json::object({
                {"version", localcore_core_version()},
                {"abi", LOCALCORE_CORE_ABI_VERSION},
                {"vision", runtime.vision != nullptr},
                {"specTypes", detected},
                {"specType", spec_ready ? spec_type : std::string("none")},
        });
        set_string(result_json, result.dump());
        if (error != nullptr) *error = nullptr;
        return 0;
    } catch (const std::exception & failure) {
        try { engine(instance).unload(); } catch (...) {}
        set_string(error, failure.what());
        return 1;
    }
}

extern "C" LOCALCORE_EXPORT int localcore_core_estimate_memory(
        void * instance, const char * request_json, char ** result_json, char ** error) {
    if (result_json != nullptr) *result_json = nullptr;
    if (error != nullptr) *error = nullptr;
    try {
        Engine & runtime = engine(instance);
        std::lock_guard<std::mutex> lock(runtime.operation);
        const common_json request = common_json::parse(request_json == nullptr ? "" : request_json);
        // A separate progress object keeps graph reservation away from the active model's state.
        std::atomic_bool cancelled{false};
        PrefillProgress progress{cancelled};
        const auto context_params = context_parameters(request, progress);
        auto model_params = llama_model_default_params();
        model_params.no_alloc = true;
        model_params.load_mode = LLAMA_LOAD_MODE_NONE;
        const std::string path = required(request, "modelPath").get<std::string>();
        const std::string ple_path = string_value(request, "plePath");
        std::vector<std::string> estimate_paths = { path };
        if (!ple_path.empty()) estimate_paths.push_back(ple_path);
        std::vector<const char *> estimate_c_paths;
        estimate_c_paths.reserve(estimate_paths.size());
        for (const auto & item : estimate_paths) estimate_c_paths.push_back(item.c_str());
        owned<llama_model, llama_model_free> model(
                llama_model_load_from_splits(estimate_c_paths.data(), estimate_c_paths.size(), model_params),
                llama_model_free);
        if (!model) throw std::runtime_error("内存估算无法读取模型结构: " + path);
        owned<llama_context, llama_free> context(llama_init_from_model(model.get(), context_params), llama_free);
        if (!context) throw std::runtime_error("内存估算无法规划上下文和计算图");
        uint64_t weights = 0, cache = 0, compute = 0, mmproj = 0;
        for (const auto & entry : llama_get_memory_breakdown(context.get())) {
            weights += entry.second.model;
            cache += entry.second.context;
            compute += entry.second.compute;
        }
        const std::string draft_path = string_value(request, "draftPath");
        const std::string mmproj_path = string_value(request, "mmprojPath");
        if (!mmproj_path.empty()) {
            const auto memory = mtmd_get_memory_usage(mmproj_path.c_str(),
                    vision_parameters(context_params.n_threads, progress));
            // A projector without any reported allocations is not a valid estimate.
            if (memory.backend_mem_usage.empty()) throw std::runtime_error("内存估算无法规划 MMPROJ: " + mmproj_path);
            for (const auto & entry : memory.backend_mem_usage) mmproj += entry.second;
        }
        common_json result = common_json::object({
                {"version", localcore_core_version()},
                {"modelBytes", weights}, {"contextBytes", cache}, {"computeBytes", compute},
                {"mmprojBytes", mmproj}, {"totalBytes", weights + cache + compute + mmproj},
                {"contextSize", llama_n_ctx(context.get())},
                {"batchSize", llama_n_batch(context.get())},
                {"microBatchSize", llama_n_ubatch(context.get())},
                {"hasMmproj", !mmproj_path.empty()},
                {"specTypes", detect_spec_types(path, draft_path)},
        });
        set_string(result_json, result.dump());
        return 0;
    } catch (const std::exception & failure) {
        set_string(error, failure.what());
        return 1;
    }
}

extern "C" LOCALCORE_EXPORT int localcore_core_unload_model(void * instance, char ** error) {
    try {
        Engine & runtime = engine(instance);
        std::lock_guard<std::mutex> lock(runtime.operation);
        runtime.unload();
        if (error != nullptr) *error = nullptr;
        return 0;
    } catch (const std::exception & failure) {
        set_string(error, failure.what());
        return 1;
    }
}

static int infer_impl(void * instance, const char * request_json, localcore_token_callback token_callback,
        void * token_user_data, localcore_progress_callback progress_callback,
        void * progress_user_data, localcore_progress_callback2 progress_callback2,
        void * progress_user_data2, char ** result_json, char ** error, bool json_events = false);

extern "C" LOCALCORE_EXPORT int localcore_core_infer(
        void * instance, const char * request_json, localcore_token_callback callback,
        void * user_data, char ** result_json, char ** error) {
    return localcore_core_infer2(instance, request_json, callback, user_data,
            nullptr, nullptr, result_json, error);
}

extern "C" LOCALCORE_EXPORT int localcore_core_infer2(
        void * instance, const char * request_json, localcore_token_callback token_callback,
        void * token_user_data, localcore_progress_callback progress_callback,
        void * progress_user_data, char ** result_json, char ** error) {
    return infer_impl(instance, request_json, token_callback, token_user_data,
            progress_callback, progress_user_data, nullptr, nullptr, result_json, error);
}

extern "C" LOCALCORE_EXPORT int localcore_core_infer3(
        void * instance, const char * request_json, localcore_token_callback token_callback,
        void * token_user_data, localcore_progress_callback2 progress_callback,
        void * progress_user_data, char ** result_json, char ** error) {
    return infer_impl(instance, request_json, token_callback, token_user_data,
            nullptr, nullptr, progress_callback, progress_user_data, result_json, error);
}

extern "C" LOCALCORE_EXPORT int localcore_core_infer4(
        void * instance, const char * request_json, localcore_token_callback event_callback,
        void * event_user_data, localcore_progress_callback2 progress_callback,
        void * progress_user_data, char ** result_json, char ** error) {
    return infer_impl(instance, request_json, event_callback, event_user_data,
            nullptr, nullptr, progress_callback, progress_user_data, result_json, error, true);
}

static int infer_impl(void * instance, const char * request_json, localcore_token_callback token_callback,
        void * token_user_data, localcore_progress_callback progress_callback,
        void * progress_user_data, localcore_progress_callback2 progress_callback2,
        void * progress_user_data2, char ** result_json, char ** error, bool json_events) {
    bool computing = false;
    bool model_ready = false;
    try {
        Engine & runtime = engine(instance);
        std::lock_guard<std::mutex> lock(runtime.operation);
        if (runtime.model == nullptr || runtime.context == nullptr) throw std::runtime_error("尚未加载模型");
        model_ready = true;
        runtime.cancelled.store(false, std::memory_order_relaxed);
        runtime.progress.start(progress_callback, progress_user_data, progress_callback2, progress_user_data2);
        struct ProgressScope {
            PrefillProgress & progress;
            ~ProgressScope() { progress.stop(); }
        } progress_scope{runtime.progress};
        // Reconcile a Java interrupt that raced with the per-request reset before
        // parsing templates or starting any compute, even if no token is emitted.
        runtime.progress.preparing("request_prepare");
        common_json request = common_json::parse(request_json == nullptr ? "" : request_json);
        // data=false 只重置 cell 元数据（pos/seq_id），新解码会覆盖旧 KV 数据。
        // data=true 会 ggml_backend_buffer_clear 清零整个 KV buffer：大 context
        // 下是数 GB memset，落在首字前的静默期，正是冷启动慢且无进度的根因。
        // 上游 llama.android 示例同样使用 false。
        llama_memory_clear(llama_get_memory(runtime.context), false);
        std::string kind = string_value(request, "type");
        common_chat_params chat;
        common_chat_params * chat_pointer = nullptr;
        std::string prompt;
        if (kind == "chat") {
            chat = format_chat(runtime, request);
            chat_pointer = &chat;
            prompt = chat.prompt.str();
        } else if (kind == "complete") {
            prompt = required(request, "prompt").get<std::string>();
        } else {
            throw std::invalid_argument("未知推理类型: " + kind);
        }
        std::vector<std::string> media_paths = string_array(request, "mediaPaths");
        common_params_sampling params = sampling_params(runtime, request, chat_pointer);
        int32_t max_tokens = int_value(request, "max_tokens", 1024);
        auto stops = string_array(request, "stop");
        OutputStream stream(chat_pointer, token_callback, token_user_data, json_events);
        computing = true;
        int prompt_tokens = media_paths.empty()
                ? evaluate_text(runtime, prompt)
                : evaluate_media(runtime, prompt, media_paths);
        int completion_tokens = 0;
        std::string finish_reason;
        std::string text = runtime.spec
                ? generate_speculative(runtime, params, max_tokens, stops, completion_tokens, stream, finish_reason)
                : generate(runtime, params, max_tokens, stops, completion_tokens, stream, finish_reason);
        runtime.progress.verify_complete();
        runtime.progress.stop();
        auto result = make_result(prompt_tokens, completion_tokens, text, chat_pointer == nullptr ? nullptr : &stream.message);
        result["finishReason"] = finish_reason;
        std::fprintf(stderr, "LocalCore request=%s finish=%s promptTokens=%d completionTokens=%d\n",
                string_value(request, "_requestId", "local").c_str(), finish_reason.c_str(), prompt_tokens, completion_tokens);
        LC_LOG("request=%s finish=%s promptTokens=%d completionTokens=%d path=%s",
                string_value(request, "_requestId", "local").c_str(), finish_reason.c_str(),
                prompt_tokens, completion_tokens, runtime.spec ? "speculative" : "plain");
        set_string(result_json, result.dump());
        if (error != nullptr) *error = nullptr;
        return 0;
    } catch (const std::exception & failure) {
        set_string(error, failure.what());
        bool cancelled = dynamic_cast<const RequestCancelled *>(&failure) != nullptr
                || (instance != nullptr && static_cast<Engine *>(instance)->cancelled.load());
        bool invalid = model_ready && !computing;
        int code = cancelled ? 3 : invalid ? 2 : 1;
        std::fprintf(stderr, "LocalCore infer failure code=%d computing=%d error=%s\n", code, computing, failure.what());
        return code;
    }
}

extern "C" LOCALCORE_EXPORT void localcore_core_cancel(void * instance) {
    if (instance != nullptr) static_cast<Engine *>(instance)->cancelled.store(true, std::memory_order_relaxed);
}

extern "C" LOCALCORE_EXPORT void localcore_core_free_string(char * value) {
    std::free(value);
}
