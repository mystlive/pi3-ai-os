// Pi 3 AI daemon. The supervisor checks the configured model policy before exec and
// provides a connected AF_UNIX/SOCK_SEQPACKET endpoint on file descriptor 3.
#include <llama.h>
#include <ggml-cpu.h>

#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <cstddef>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
constexpr int channel = 3;
constexpr int max_packet = 4096;
constexpr int context_size = 512;
int threads = 4;
bool benchmark = false;

// Installed before starting the worker pool so that every thread inherits it.
// Only inherited IPC is needed. The read-only GGUF is opened by llama.cpp.
bool restrict_process() {
#if defined(__aarch64__)
    constexpr auto arch = AUDIT_ARCH_AARCH64;
#elif defined(__x86_64__)
    constexpr auto arch = AUDIT_ARCH_X86_64;
#else
#error Unsupported platform
#endif
// Older headers predate io_uring. Both supported ABIs use syscall 425.
#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#endif
#define BLOCK(n) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_##n, 0, 1), \
                 BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, arch, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BLOCK(execve), BLOCK(execveat), BLOCK(socket), BLOCK(socketpair),
        BLOCK(connect), BLOCK(bind), BLOCK(listen), BLOCK(accept), BLOCK(accept4),
        BLOCK(ptrace), BLOCK(io_uring_setup), BLOCK(unshare), BLOCK(setns),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    };
#undef BLOCK
    sock_fprog prog = {static_cast<unsigned short>(std::size(filter)), filter};
    return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) == 0;
}

struct Action {
    const char *label;
    const char *json;
};
constexpr Action actions[] = {
    {"CPU温度 / CPU temperature", R"({"op":"read","id":"cpu_temp"})"},
    {"空きメモリ / free memory", R"({"op":"read","id":"mem_free"})"},
    {"電源状態 / power status", R"({"op":"read","id":"power"})"},
    {"LED点灯 / LED on", R"({"op":"set","id":"led","value":true})"},
    {"LED消灯 / LED off", R"({"op":"set","id":"led","value":false})"},
    {"不明 / other or ambiguous", R"({"op":"unknown"})"},
};

// Build both the instruction and GBNF from the same list. The supervisor
// still validates every proposal and obtains consent for changes.
std::string operation_prompt() {
    std::string s = "Choose the single matching JSON action. Return only its JSON.";
    for (auto &a : actions) {
        s += '\n';
        s += a.label;
        s += ": ";
        s += a.json;
    }
    return s;
}

std::string grammar() {
    std::string s = "root ::= ";
    const char *sep = "";
    for (auto &a : actions) {
        s += sep;
        s += '"';
        for (char c : std::string_view(a.json)) {
            if (c == '"' || c == '\\') s += '\\';
            s += c;
        }
        s += '"';
        sep = " | ";
    }
    return s + "\n";
}

void write_packet(std::string_view msg) {
    if (msg.size() > max_packet) throw std::runtime_error("packet too large");
    ssize_t n;
    do {
        n = send(channel, msg.data(), msg.size(), MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n != static_cast<ssize_t>(msg.size())) throw std::runtime_error("IPC send failed");
}

// A UTF-8 character may span several tokens. Trim incomplete characters
// only when the generation budget is exhausted. Reject control sequences.
bool valid_text(std::string &s, bool truncated, bool multiline=false) {
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        if (c < 0x80) {
            if (multiline && c=='\n') { ++i; continue; }
            if (c == '\r' || c == '\n' || c == '\t') s[i] = ' ';
            else if (c < 32 || c == 127) return false;
            ++i;
            continue;
        }
        if (c < 0xc2 || c > 0xf4) return false;
        size_t len = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (i + len > s.size()) {
            if (!truncated) return false;
            s.resize(i);
            break;
        }
        for (size_t j = 1; j < len; ++j) {
            if ((s[i+j] & 0xc0) != 0x80) return false;
        }
        unsigned char next = s[i+1];
        if ((c == 0xe0 && next < 0xa0) || (c == 0xed && next >= 0xa0) ||
            (c == 0xf0 && next < 0x90) || (c == 0xf4 && next > 0x8f) ||
            (c == 0xc2 && next < 0xa0)) return false;
        i += len;
    }
    return s.find_first_not_of(' ') != std::string::npos;
}

void decode(llama_context *ctx, llama_token *tokens, int n) {
    if (llama_decode(ctx, llama_batch_get_one(tokens, n)) != 0)
        throw std::runtime_error("decode failed");
    if (!benchmark) write_packet("PROGRESS");
}

enum class Output { normal, buttons, edit, block };
std::string infer(llama_model *model, llama_context *ctx, bool op, const std::string &user, bool probe, bool rule=false, Output mode=Output::normal) {
    const bool code=mode!=Output::normal;
    const bool edit=mode==Output::edit || mode==Output::block;
    const bool block=mode==Output::block;
    static const char edit_prompt[] =
        "Rewrite the Python mouse program. Output only the modified program. "
        "Use separate if statements for each requested event. "
        "numlock and timer use 1 for on and 0 for off. interval is in milliseconds.";
    static const char block_prompt[] =
        "Modify the original Python program. Output only the requested event's if block. "
        "numlock and timer use 1 for on and 0 for off. interval is in milliseconds.";
    // The event interface fixes the sections, never their instructions.
    static const std::string event_rules=R"(
body ::= ":\n    " assign
assign ::= "numlock = " ("1" | "0" | "1 - numlock") | "timer = " [01] | "interval " ("+=" | "-=") " 100"
)";
    static const std::string edit_rules=R"(root ::= "if left" pair "\nelif right" pair "\nelif wheel_up" body "\nelif wheel_down" body "\nelif tick" body
pair ::= body "\n    " assign)" + event_rules;
    std::string block_rules;
    if (block) {
        const std::string name=user.substr(0,user.find(' '));
        if (name!="left" && name!="right" && name!="wheel_up" && name!="wheel_down" && name!="tick")
            return "ERROR Invalid event";
        block_rules="root ::= \"if "+name+"\" body";
        if (name=="left" || name=="right") block_rules+=R"( "\n    " assign)";
        block_rules+=event_rules;
    }
    // Constrain syntax and I/O names only. The model chooses each condition
    // and assignment. No default branch means an unhandled click does nothing.
    static const char code_prompt[] =
        "Write Python if statements for mouse buttons. Set numlock = 1 for ON or "
        "numlock = 0 for OFF. Only handle buttons named by the user.";
    static const char code_grammar[] = R"(root ::= "if " clause ("\n" ("if " | "elif ") clause){0,3}
clause ::= button ":\n    numlock = " [01]
button ::= "left" | "right" | "middle" | "side" | "extra" | "forward" | "back" | "task"
)";
    static const char rule_prompt[] = R"(Extract a temperature rule for a virtual LED. Example: 35℃以上で点灯、31℃以下で消灯 → {"on":35,"off":31}. Copy both integer Celsius thresholds. If either is missing, unsupported or unclear, return {}.)";
    static const char rule_grammar[] = R"(root ::= "{}" | "{\"on\":" num ",\"off\":" num "}"
num ::= [0-9] | [1-9] [0-9]
)";
    static const std::string instruction = operation_prompt();
    static const std::string rules = grammar();
    const auto *vocab = llama_model_get_vocab(model);
    const char *tmpl = llama_model_chat_template(model, nullptr);
    if (!tmpl) throw std::runtime_error("missing chat template");
    const llama_chat_message messages[] = {
        {"system", block ? block_prompt : edit ? edit_prompt : code ? code_prompt : rule ? rule_prompt : probe ? "Classify: temperature, memory, power." : op ? instruction.c_str() : "Answer briefly in the user's language."},
        {"user", user.c_str()}
    };
    char prompt[8192];
    const int bytes = llama_chat_apply_template(tmpl, messages, 2, true, prompt, sizeof prompt);
    if (bytes <= 0 || bytes >= static_cast<int>(sizeof prompt)) return "ERROR chat template";
    const int limit = op ? 48 : 128;
    std::array<llama_token, context_size> tokens;
    const int count = llama_tokenize(vocab, prompt, bytes, tokens.data(), context_size-limit, true, true);
    if (count <= 0) return "ERROR input too long";

    // The previous request has no influence on the new one, even when
    // switching between a free-form question and a control operation.
    llama_memory_clear(llama_get_memory(ctx), true);
    auto *chain = llama_sampler_chain_init(llama_sampler_chain_default_params());
    std::unique_ptr<llama_sampler, decltype(&llama_sampler_free)> sampler(chain, llama_sampler_free);
    if (!chain) throw std::runtime_error("sampler allocation failed");
    if (op || code) {
        const char *format = block ? block_rules.c_str() : edit ? edit_rules.c_str() : code ? code_grammar :
            rule ? rule_grammar : probe ? "root ::= \"temperature\" | \"memory\" | \"power\"\n" : rules.c_str();
        auto *constraint = llama_sampler_init_grammar(vocab, format, "root");
        if (!constraint) throw std::runtime_error("invalid grammar");
        llama_sampler_chain_add(chain, constraint);
    }
    llama_sampler_chain_add(chain, llama_sampler_init_greedy());

    const auto start = ggml_time_us();
    for (int i = 0; i < count; i += 64) {
        decode(ctx, tokens.data()+i, std::min(count-i, 64));
    }
    const auto prefill = ggml_time_us();
    std::string result;
    bool complete = false;
    int generated = 0;
    for (int i = 0; i < limit; ++i) {
        llama_token token = llama_sampler_sample(chain, ctx, -1);
        if (token == LLAMA_TOKEN_NULL) throw std::runtime_error("sampling failed");
        if (llama_vocab_is_eog(vocab, token)) {
            complete = true;
            break;
        }
        char piece[512];
        const int len = llama_token_to_piece(vocab, token, piece, sizeof piece, 0, false);
        if (len <= 0 || result.size()+len > max_packet-8) return "ERROR invalid output";
        result.append(piece, len);
        ++generated;
        if (probe && (result == "temperature" || result == "memory" || result == "power")) {
            complete = true;
            break;
        }
        if (op && result.back() == '}') {
            complete = true;
            break;
        }
        if (i+1 < limit) decode(ctx, &token, 1);
    }
    fprintf(stderr, "aid: %s input=%d output=%d prefill_ms=%.1f eval_ms=%.1f\n",
            block ? "block" : edit ? "edit" : code ? "code" : rule ? "rule" : probe ? "probe" : op ? "op" : "chat", count, generated, (prefill-start)/1000.,
            (ggml_time_us()-prefill)/1000.);
    if (code) return complete && !result.empty() && result.find_first_not_of("abcdefghijklmnopqrstuvwxyz_ :\n=01+-")==std::string::npos
                     ? "TEXT " + result : "ERROR Incomplete code";
    if (rule) return complete ? "DRAFT " + result : "ERROR Incomplete rule";
    if (probe && complete) {
        const int index = result == "temperature" ? 0 : result == "memory" ? 1 : 2;
        return std::string("RESULT ") + actions[index].json;
    }
    if (op) {
        if (complete) {
            for (auto &a : actions) if (result == a.json) return "RESULT " + result;
        }
        return "ERROR invalid operation";
    }
    if (!valid_text(result, !complete)) return "ERROR invalid answer";
    return "TEXT " + result + (complete ? "" : "...");
}

void serve(llama_model *model, llama_context *ctx) {
    write_packet("READY");
    while (true) {
        char packet[max_packet];
        ssize_t n = recv(channel, packet, sizeof packet, MSG_TRUNC);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw std::runtime_error("IPC receive failed");
        if (n == 0) break;
        if (n > max_packet) {
            write_packet("ERROR packet too large");
            continue;
        }
        std::string_view request(packet, n);
        const bool probe = request == "BOOT CPU温度を確認";
        const bool rule = request.substr(0,5)=="RULE ";
        const Output mode = request.substr(0,5)=="CODE " ? Output::buttons :
            request.substr(0,5)=="EDIT " ? Output::edit :
            request.substr(0,5)=="PART " ? Output::block : Output::normal;
        const bool op = rule || probe || request.substr(0,3) == "OP ";
        if (!op && mode==Output::normal && request.substr(0,5) != "CHAT ") {
            write_packet("ERROR unexpected request");
            continue;
        }
        std::string user(request.substr((rule || probe) ? 5 : op ? 3 : 5));
        if (!valid_text(user, false, mode==Output::edit || mode==Output::block) || user.find("<|") != std::string::npos) {
            write_packet("ERROR invalid input");
            continue;
        }
        write_packet(infer(model, ctx, op, user, probe, rule, mode));
    }
}

void run(const char *path) {
    if (!llama_supports_mmap()) throw std::runtime_error("mmap unavailable");
    auto mp = llama_model_default_params();
    mp.n_gpu_layers = 0;
    mp.load_mode = LLAMA_LOAD_MODE_MMAP;
    mp.use_extra_bufts = false;
    std::unique_ptr<llama_model, decltype(&llama_model_free)> model(
        llama_model_load_from_file(path, mp), llama_model_free);
    if (!model) throw std::runtime_error("model load failed");

    auto tp = ggml_threadpool_params_default(threads);
    tp.poll = 0;
    std::unique_ptr<ggml_threadpool, decltype(&ggml_threadpool_free)> pool(
        ggml_threadpool_new(&tp), ggml_threadpool_free);
    if (!pool) throw std::runtime_error("threadpool failed");

    auto cp = llama_context_default_params();
    cp.n_ctx = context_size;
    cp.n_seq_max = 1;
    cp.n_batch = 64;
    cp.n_ubatch = 32;
    cp.n_outputs_max = 1;
    cp.n_outputs_max_per_seq = 1;
    cp.n_threads = cp.n_threads_batch = threads;
    cp.type_k = cp.type_v = GGML_TYPE_F16;
    std::unique_ptr<llama_context, decltype(&llama_free)> ctx(
        llama_init_from_model(model.get(), cp), llama_free);
    if (!ctx || !llama_get_memory(ctx.get())) throw std::runtime_error("context failed");
    llama_attach_threadpool(ctx.get(), pool.get(), pool.get());
    fprintf(stderr, "aid: ctx=%u batch=%u ubatch=%u threads=%d batch_threads=%d\n",
            llama_n_ctx(ctx.get()), llama_n_batch(ctx.get()), llama_n_ubatch(ctx.get()),
            llama_n_threads(ctx.get()), llama_n_threads_batch(ctx.get()));
    if (benchmark) {
        auto answer = infer(model.get(), ctx.get(), true, "CPU温度を確認", true);
        if (answer != std::string("RESULT ") + actions[0].json)
            throw std::runtime_error("probe mismatch");
        puts("probe OK");
    } else serve(model.get(), ctx.get());
    llama_detach_threadpool(ctx.get());
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--bench" &&
        std::string_view(argv[2]).size() == 1 && argv[2][0] >= '1' && argv[2][0] <= '4') {
        threads = argv[2][0] - '0';
        benchmark = true;
    } else if (argc != 2) {
        fprintf(stderr, "usage: aid /model/qwen.gguf\n");
        return 2;
    }
    if (!restrict_process()) {
        perror("aid: seccomp");
        return 1;
    }
    llama_backend_init();
    int status = 0;
    try {
        run(benchmark ? "/model/qwen.gguf" : argv[1]);
    } catch (const std::exception &e) {
        fprintf(stderr, "aid: %s\n", e.what());
        const char err[] = "ERROR inference unavailable";
        send(channel, err, sizeof(err)-1, MSG_NOSIGNAL);
        status = 1;
    }
    llama_backend_free();
    return status;
}
