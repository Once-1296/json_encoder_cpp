// json_encoder_cli: the pipeline's C++ encoder. Same flags as polyglot.pyencoder:
//
//   json_encoder_cli --staging DIR --segments DIR [--watch]
//                    [--retention-gb GB] [--retention SRC=GB]... [--threads N]
//                    [--batch-rows N] [--zstd-level N] [--profile auto|generic]
#include "json_encoder_cpp/encoder.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int)
{
    g_stop.store(true);
}

[[noreturn]] void usage(const char* why)
{
    std::fprintf(stderr,
                 "json_encoder_cli: %s\n"
                 "usage: json_encoder_cli --staging DIR --segments DIR [--watch] [--retention-gb GB]\n"
                 "       [--retention SRC=GB]... [--threads N] [--batch-rows N] [--zstd-level N]\n"
                 "       [--profile auto|generic]\n",
                 why);
    std::exit(64);
}

} // namespace

int main(int argc, char** argv)
{
    json_encoder_cpp::Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> std::string_view {
            if (i + 1 >= argc) {
                usage(("missing value for " + std::string(a)).c_str());
            }
            return argv[++i];
        };
        if (a == "--staging") {
            o.staging = next();
        } else if (a == "--segments") {
            o.segments = next();
        } else if (a == "--watch") {
            o.watch = true;
        } else if (a == "--retention-gb") {
            o.retention_gb = std::stod(std::string(next()));
        } else if (a == "--retention") {
            const std::string_view v = next();
            const auto eq = v.find('=');
            if (eq == std::string_view::npos) {
                usage("--retention wants SRC=GB");
            }
            o.retention[std::string(v.substr(0, eq))] = std::stod(std::string(v.substr(eq + 1)));
        } else if (a == "--threads") {
            o.threads = static_cast<unsigned>(std::stoul(std::string(next())));
        } else if (a == "--batch-rows") {
            o.batch_rows = std::stoul(std::string(next()));
        } else if (a == "--zstd-level") {
            o.zstd_level = std::stoi(std::string(next()));
        } else if (a == "--profile") {
            const std::string_view v = next();
            if (v == "auto") {
                o.profile = json_encoder_cpp::Profile::Auto;
            } else if (v == "generic") {
                o.profile = json_encoder_cpp::Profile::Generic;
            } else {
                usage("--profile must be auto or generic");
            }
        } else if (a == "--config") {
            next(); // accepted for parity with pyencoder; paths come from --staging/--segments
        } else if (a == "-h" || a == "--help") {
            usage("help");
        } else {
            usage(("unknown flag " + std::string(a)).c_str());
        }
    }
    if (o.staging.empty() || o.segments.empty()) {
        usage("--staging and --segments are required");
    }

    struct sigaction sa = {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    try {
        return json_encoder_cpp::run(o, g_stop);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "{\"level\":\"ERROR\",\"msg\":\"fatal\",\"err\":\"%s\"}\n", e.what());
        return 1;
    }
}
