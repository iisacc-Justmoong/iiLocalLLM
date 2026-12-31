#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <string_view>
#include <vector>
#include <format>
#include <iiSDKCore/Core/Text/Arguments.h>
#include <iiSDKCore/Core/Text/Number.h>
#include <thread>
#include "IpcClient.h"
#include "IpcEndpoint.h"
#include "PrivateFile.h"
#include <iostream>
#include <optional>
#include <cmath>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#include <poll.h>
#include <cerrno>
#endif

namespace {
volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }
void printJson(const ii::json::Item& value)
{
    std::cout << ii::json::serialize(value) << '\n';
}
bool terminalInput()
{
#ifdef _WIN32
    return _isatty(_fileno(stdin));
#else
    return isatty(fileno(stdin));
#endif
}
class Input {
public:
    std::optional<std::string> line()
    {
#if defined(__unix__) || defined(__APPLE__)
        while (!buffer.contains('\n') && !ended) read();
        if (buffer.empty() && ended) return std::nullopt;
        const auto end = buffer.find('\n');
        const auto bytes=end==std::string::npos?std::exchange(buffer,{}):buffer.substr(0,end);
        if(end!=std::string::npos)buffer.erase(0,end+1);
        return std::string(bytes);
#else
        std::string value;
        char ch;
        while(std::cin.get(ch) && ch!='\n'){
            if(value.size()>=1024*1024)throw std::runtime_error("Input exceeds 1 MiB bytes");
            value+=ch;
        }
        if(!std::cin && value.empty())return {};
        return value;
#endif
    }
    std::string all()
    {
#if defined(__unix__) || defined(__APPLE__)
        while (!ended) read();
        return std::string(buffer);
#else
        std::string result;
        for(char ch;result.size()<=1024*1024 && std::cin.get(ch);)result+=ch;
        if (result.size() > 1024 * 1024) throw std::runtime_error("Input exceeds 1 MiB characters");
        return result;
#endif
    }
private:
#if defined(__unix__) || defined(__APPLE__)
    std::string buffer;
    bool ended = false;
    void read()
    {
        if (interrupted) throw std::runtime_error("Interrupted");
        pollfd input{fileno(stdin), POLLIN, 0};
        const auto ready = ::poll(&input, 1, 100);
        if (ready < 0) { if (errno == EINTR) return; throw std::runtime_error("Cannot poll stdin"); }
        if (!ready) return;
        char bytes[4096];
        const auto count = ::read(fileno(stdin), bytes, sizeof(bytes));
        if (count < 0) { if (errno == EINTR) return; throw std::runtime_error("Cannot read stdin"); }
        if (!count) ended = true;
        else buffer+=std::string_view(bytes,count);
        if (buffer.size() > 1024 * 1024) throw std::runtime_error("Input exceeds 1 MiB bytes");
    }
#else
#endif
};
}
int main(int argc, char** argv)
{
    try {
        const std::vector<ii::core::Option> optionsSpec={
            {"help","Display usage","","","h"},{"version","Display version","","","v"},
            {"socket", "Daemon endpoint (default: IILLM_SOCKET or per-user endpoint)", "path", "", "s"},
        {"json", "Print machine-readable results"}, {"keep-alive", "Model idle retention, e.g. 5m or 0", "duration"},
        {"max-tokens", "Maximum generated tokens", "count", "256"},
        {"temperature", "Sampling temperature in [0, 10]; 0 selects greedy decoding", "value", "0.7"},
        {"system", "System prompt for run", "text"},
        {"options", "JSON file containing generation controls for run", "file"},
        {"auth-file", "Private file containing the app token for rpc.", "file"},
        {"defaults", "Include literal defaults in parameter exports"},
        {"redact", "Redact sensitive fields in parameter exports"}};
        const auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),optionsSpec);
        if(parser.present("version")) {std::cout<<"iillm "<<IILOCALLLM_APP_VERSION<<'\n';return 0;}
        if(parser.present("help") || parser.positionals.empty()){
            std::cout<<"iillm [options] run MODEL [PROMPT] | models | pull MODEL | ps | parameters [GROUP [FILE]] | rpc METHOD [FILE]\n"<<ii::core::option_help(optionsSpec);
            return parser.present("help")?0:2;
        }
        const auto& args=parser.positionals;
    std::signal(SIGINT, interrupt); std::signal(SIGTERM, interrupt);
    const auto endpoint = parser.present("socket") ? parser.get("socket") : iiLocalLLMClient::defaultEndpoint();
        iiLocalLLMClient::IpcClient client(endpoint, &interrupted);
        const auto command = args.front();
        const bool json = parser.present("json");
        auto readObject = [](const std::string& path) {
            const auto bytes=iiFileProvider::native::File::read(iiFileProvider::fsio::path(path),1024*1024);
            auto document=ii::json::read_document(bytes).value_or(ii::json::Item{});
            if(!document.is_object())
                throw std::runtime_error("Configuration file must contain a JSON object");
            return document.object();
        };
        if (command == "rpc") {
            if (args.size() < 2 || args.size() > 3 || !parser.present("auth-file"))
                throw std::runtime_error("Usage: iillm --auth-file FILE rpc METHOD [PARAMS_JSON_FILE]");
            const auto token = ii::core::trim_ascii(std::string(iiLocalLLMClient::readPrivateFile(parser.get("auth-file"), 512)));
            if (token.size() < 32 || token.size() > 256) throw std::runtime_error("Invalid app token length");
            const auto params = args.size() == 3 ? readObject(args[2]) : ii::json::Object{};
            printJson(client.call(args[1], params, [json](const ii::json::Object& event) { if (json) printJson(event); }, 300000, token));
        } else if (command == "parameters") {
            if (args.size() > 3) throw std::runtime_error("Usage: iillm parameters [GROUP [FILE]]");
            if (args.size() == 1) {
                const auto groups = client.call("parameters.list");
                if (json) printJson(groups);
                else for (const auto& group : groups.array()) {
                    const auto object = group.object();
                    std::cout << object.field("id").text() << '\t'
                        << object.field("fields").int32() << " fields\t"
                        << object.field("phase").text() << '\n';
                }
            } else if (args.size() == 2) printJson(client.call("parameters.get", {{"group",args[1]}}));
            else printJson(client.call("parameters.validate", {{"group",args[1]},{"values",readObject(args[2])},
                {"defaults",parser.present("defaults")},{"redact",parser.present("redact")}}));
        } else if (command == "models" || command == "ps") {
            if (args.size() != 1) throw std::runtime_error("models/ps do not accept positional arguments");
            const auto result = client.call(command == "models" ? "models.list" : "models.loaded");
            if (json) printJson(result);
            else {
                const auto models = command == "models" ? result.object().field("models").array() : result.array();
                if (models.empty()) std::cout << (command == "ps" ? "No resident models.\n" : "No installed models. Use iillm pull MODEL.\n");
                for (const auto& value : models) {
                    const auto m = value.object();
                    std::cout << m.field("model").text();
                    if (command == "ps") {
                        const auto bytes = m.field("memory").object().field("estimated_bytes").number();
                        std::cout << "\t" << std::format("{:.2f}",bytes/(1024*1024*1024)) << " GiB estimated\t"
                            << m.field("execution").object().field("backend").text() << "\t";
                        if (m.field("active_requests").int32()) std::cout << "active";
                        else std::cout << m.field("expires_in_ms").integer() << " ms until idle expiry";
                    } else std::cout << "\t" << (m.field("loaded").flag() ? "loaded" : "unloaded");
                    std::cout << '\n';
                }
                if (command == "models") for (const auto& issue : result.object().field("issues").array())
                    std::cerr << "Catalog issue: " << issue.object().field("message").text() << '\n';
            }
        } else if (command == "pull") {
            if (args.size() != 2) throw std::runtime_error("Usage: iillm pull MODEL");
            const auto result = client.call("models.pull", {{"model", args[1]}}, [json](const ii::json::Object& event) {
                if (!json && event.field("event") == "progress")
                    std::cerr << '\r' << event.field("file").text() << ": "
                        << event.field("received_bytes").integer() << '/' << event.field("total_bytes").integer() << " bytes" << std::flush;
            }, 24 * 60 * 60 * 1000);
            if (json) printJson(result);
            else std::cout << '\n' << result.object().field("model").text() << " installed and verified.\n";
        } else if (command == "run") {
            if (args.size() < 2) throw std::runtime_error("Usage: iillm run MODEL [PROMPT]");
            const int maxTokens=ii::core::parse_integer<int>(parser.get("max-tokens")).value_or(-1);
            if (maxTokens < 1 || maxTokens > 1048576) throw std::runtime_error("max-tokens must be 1..1048576");
            const double temperature=ii::core::parse_decimal(parser.get("temperature")).value_or(-1);
            if (!std::isfinite(temperature) || temperature < 0 || temperature > 10)
                throw std::runtime_error("temperature must be a finite number in [0, 10]");
            auto generation = parser.present("options") ? readObject(parser.get("options")) : ii::json::Object{};
            if (parser.present("max-tokens")) generation.set("max_tokens", maxTokens);
            if (parser.present("temperature")) generation.set("temperature", temperature);
            const auto session = client.call("sessions.create", {{"model", args[1]}, {"system", parser.get("system")}}).object().field("session_id").text();
            auto close = [&] {
                iiLocalLLMClient::IpcClient cleanup(endpoint);
                (void)cleanup.call("sessions.close", {{"session_id", session}}, {}, 10000);
            };
            try {
                auto run = [&](const std::string& prompt) {
                    ii::json::Object request{{"session_id", session}, {"prompt", prompt},
                        {"options", generation}};
                    if (parser.present("keep-alive")) request.set("keep_alive", parser.get("keep-alive"));
                    const auto result = client.call("chat", request, [json](const ii::json::Object& event) {
                        if (!json && event.field("event") == "delta") std::cout << event.field("text").text() << std::flush;
                    });
                    if (json) printJson(result); else std::cout << '\n';
                    std::cout << std::flush;
                };
                if(args.size()>2)run(ii::core::join_fields(std::vector<std::string>(args.begin()+2,args.end()),' '));
                else if (!terminalInput()) {
                    Input input;
                    run(ii::core::trim_ascii(input.all()));
                } else {
                    Input input;
                    std::cerr << "Chat with " << args[1]
                        << ". /clear resets the conversation; /bye exits.\n";
                    while (!interrupted) {
                        std::cerr << "> " << std::flush;
                        const auto prompt = input.line();
                        if (!prompt || *prompt == "/bye" || *prompt == "/exit") break;
                        if (ii::core::trim_ascii(*prompt) == "/clear") {
                            (void)client.call("sessions.reset", {{"session_id", session}});
                            std::cerr << "Conversation cleared; system prompt retained.\n";
                            continue;
                        }
                        if (!ii::core::trim_ascii(*prompt).empty()) run(*prompt);
                    }
                }
            } catch (...) { try { close(); } catch (...) {} throw; }
            close();
        } else throw std::runtime_error("Unknown command. Use run, models, pull, ps, parameters, rpc or agent.");
        return interrupted ? 130 : 0;
    } catch (const std::exception& error) {
        std::cerr << "iillm: " << error.what() << '\n';
        return interrupted ? 130 : 1;
    }
}
