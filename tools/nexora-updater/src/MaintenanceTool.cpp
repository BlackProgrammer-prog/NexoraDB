#include "NativeMaintenance.h"
#include <iostream>
#include <map>
#include <set>
using namespace nexora::lifecycle;
using namespace nexora::updater;
int main(int argc, char **argv) {
    try {
        if (argc < 2)
            throw Error(
                ErrorCode::Invalid,
                "Usage: nexora-maintenance inventory|backup|verify-backup|restore --db PATH "
                "--graphs PATH --output PATH");
        std::map<std::string, std::string> args;
        for (int i = 2; i < argc; i += 2) {
            if (i + 1 >= argc || args.contains(argv[i]))
                throw Error(ErrorCode::Invalid, "Unique option/value pairs required");
            args[argv[i]] = argv[i + 1];
        }
        auto get = [&](const std::string &key) -> fs::path {
            if (!args.contains(key))
                throw Error(ErrorCode::Invalid, "Missing " + key);
            return fs::absolute(args.at(key)).lexically_normal();
        };
        std::string op = argv[1];
        std::set<std::string> allowed;
        if (op == "inventory")
            allowed = {"--db"};
        else if (op == "backup")
            allowed = {"--db", "--graphs", "--output"};
        else if (op == "verify-backup")
            allowed = {"--db", "--graphs", "--bundle", "--max-age-seconds", "--require-restore"};
        else if (op == "restore")
            allowed = {"--db", "--graphs", "--bundle", "--max-age-seconds", "--output"};
        else
            throw Error(ErrorCode::Invalid, "Unknown offline maintenance operation");
        for (const auto &[key, value] : args)
            if (!allowed.contains(key))
                throw Error(ErrorCode::Invalid, "Unknown option " + key);
        if (args.contains("--require-restore") && args.at("--require-restore") != "true" &&
            args.at("--require-restore") != "false")
            throw Error(ErrorCode::Invalid, "--require-restore must be true or false");
        auto age = [&] {
            auto value = args.at("--max-age-seconds");
            size_t used = 0;
            auto seconds = std::stoll(value, &used);
            if (used != value.size() || seconds < 1)
                throw Error(ErrorCode::Invalid, "Positive max-age-seconds required");
            return std::chrono::seconds(seconds);
        };
        Json out;
        if (op == "inventory")
            out = offline_inventory(get("--db"));
        else if (op == "backup")
            out = create_offline_backup(get("--db"), get("--graphs"), get("--output"));
        else if (op == "verify-backup")
            out = verify_offline_backup(get("--bundle"), get("--db"), get("--graphs"), age(),
                                        args.contains("--require-restore") &&
                                            args.at("--require-restore") == "true");
        else if (op == "restore")
            out = restore_offline_backup(get("--bundle"), get("--db"), get("--graphs"),
                                         get("--output"), age());
        else
            throw Error(ErrorCode::Invalid, "Unknown offline maintenance operation");
        std::cout << out.dump(2) << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << Json{{"error", e.what()}}.dump() << '\n';
        return 1;
    }
}
