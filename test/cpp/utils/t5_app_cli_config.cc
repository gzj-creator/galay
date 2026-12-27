#include "test_common.hpp"

#include <latch>
#include <sstream>

void test_parser() {
    std::cout << "=== Testing Parser ===" << std::endl;

    // Config parser
    ConfigParser config;
    std::string configContent = R"(
# Comment
[database]
host = localhost
port = 5432
name = "test_db"

[server]
port = 8080
debug = true
)";

    assert(config.parse_string(configContent));

    assert(config.get_value("database.host").value() == "localhost");
    assert(config.get_value_as<int>("database.port", 0) == 5432);
    assert(config.get_value("database.name").value() == "test_db");
    assert(config.get_value_as<int>("server.port", 0) == 8080);

    auto dbKeys = config.get_keys_in_section("database");
    assert(dbKeys.size() == 3);

    // INI parser
    IniParser ini;
    assert(ini.parse_string(configContent));
    assert(ini.get_value("database.host").value() == "localhost");
    assert(ini.get_value_as<int>("server.port", 0) == 8080);

    // Env parser
    EnvParser env;
    std::string envContent = R"(
# Environment variables
DATABASE_URL=postgres://localhost/db
export API_KEY=secret123
DEBUG=true
)";

    assert(env.parse_string(envContent));
    assert(env.get_value("DATABASE_URL").value() == "postgres://localhost/db");
    assert(env.get_value("API_KEY").value() == "secret123");
    assert(env.get_value("DEBUG").value() == "true");

    auto& manager = ParserManager::instance();
    for (const auto path : {"settings.conf", "settings.ini", "settings.env"}) {
        auto parser = manager.create_parser(path);
        assert(parser && parser->parse_string("name=galay"));
        assert(parser->get_value("name") == "galay");
    }
    assert(!manager.create_parser("settings.toml"));

    std::cout << "Parser tests passed!" << std::endl;
}

void test_parser_replacement_preserves_in_flight_factory() {
    auto& manager = ParserManager::instance();
    auto token = std::make_shared<int>(0);
    std::weak_ptr<int> lifetime = token;
    std::latch entered(1);
    std::latch resume(1);
    manager.register_parser(".concurrent", [token = std::move(token), &entered, &resume] {
        auto& wait = resume;
        entered.count_down();
        wait.wait();
        return std::make_unique<ConfigParser>();
    });

    std::jthread reader([&] {
        auto parser = manager.create_parser("settings.concurrent");
        assert(parser);
    });
    entered.wait();
    manager.register_parser(".concurrent", [] { return std::make_unique<IniParser>(); });
    const bool retained = !lifetime.expired();
    resume.count_down();
    reader.join();
    assert(retained && lifetime.expired());

    manager.register_parser(".concurrent", [&manager] {
        manager.register_parser(".nested", [] { return std::make_unique<EnvParser>(); });
        return manager.create_parser("settings.nested");
    });
    assert(manager.create_parser("settings.concurrent"));
    manager.register_parser(".concurrent", {});
    assert(!manager.create_parser("settings.concurrent"));
}

// ==================== App (Args) Tests ====================

void test_app_basic() {
    App app("test-app", "Test application");

    int boundCount = 0;
    auto& name = app.opt<std::string>("name", 'n', "User name").required();
    auto& count = app.opt<int>("count", 'c', "Count").def(1).bind(&boundCount);
    auto& verbose = app.flag("verbose", 'v', "Verbose mode");
    auto& ratio = app.opt<double>("ratio", "Ratio").def(0.5);

    bool callbackCalled = false;
    app.on([&](galay::utils::Cmd&) {
        callbackCalled = true;
        return 0;
    });

    const char* argv[] = {"test-app", "--name", "John", "-c", "5", "-v", "--ratio=0.25"};
    assert(app.run(7, argv) == 0);
    assert(callbackCalled);
    assert(name.value() == "John");
    assert(count.value() == 5 && boundCount == 5);
    assert(verbose.value());
    assert(ratio.value() == 0.25);
    assert(app.has("name") && !app.has("nope"));
}

void test_app_defaults_and_errors() {
    std::ostringstream out;
    std::ostringstream err;

    App app("test-app");
    auto& count = app.opt<int>("count", 'c', "Count").def(7);
    auto& required = app.opt<std::string>("who", 'w', "Who").required();

    const char* missing[] = {"test-app", "--count", "7"};
    assert(app.run(3, missing, out, err) == 1);
    assert(err.str().find("missing required argument: --who") != std::string::npos);
    assert(!required.is_set());
    assert(count.value() == 7);

    err.str({});
    const char* badValue[] = {"test-app", "-w", "x", "-c", "12abc"};
    assert(app.run(5, badValue, out, err) == 1);
    assert(err.str().find("invalid value: -c") != std::string::npos);

    err.str({});
    const char* unknown[] = {"test-app", "-w", "x", "--nope"};
    assert(app.run(4, unknown, out, err) == 1);
    assert(err.str().find("unknown option: --nope") != std::string::npos);

    err.str({});
    const char* noValue[] = {"test-app", "-w"};
    assert(app.run(2, noValue, out, err) == 1);
    assert(err.str().find("missing value: -w") != std::string::npos);

    // 重复解析不残留上一次状态
    const char* good[] = {"test-app", "-w", "y"};
    assert(app.run(3, good, out, err) == 0);
    assert(required.value() == "y" && count.value() == 7);
}

void test_app_flags_and_multi() {
    App app("test-app");
    auto& color = app.flag("color", "Colored output").def(true);
    auto& quiet = app.flag("quiet", 'q', "Quiet");
    auto& tags = app.opt<std::string>("tag", 't', "Tags").multi();

    std::vector<std::string> boundTags;
    tags.bind_all(&boundTags);

    const char* argv[] = {"test-app", "--no-color", "-q", "-t", "a", "--tag=b", "-tc"};
    assert(app.run(7, argv) == 0);
    assert(!color.value());
    assert(quiet.value());
    assert(tags.values().size() == 3);
    assert(tags.values()[0] == "a" && tags.values()[2] == "c");
    assert(tags.value() == "c");
    assert(boundTags == tags.values());

    const char* negated[] = {"test-app", "--no-color=true", "--no-quiet=off"};
    assert(app.run(3, negated) == 0);
    assert(!color.value() && quiet.value());
    std::ostringstream out;
    std::ostringstream err;
    const char* invalid[] = {"test-app", "--no-color=maybe"};
    assert(app.run(2, invalid, out, err) == 1);
    assert(err.str().contains("--no-color"));
    app.version("1.2.3");
    err.str({});
    const char* no_version[] = {"test-app", "--no-version"};
    assert(app.run(2, no_version, out, err) == 1);
    assert(err.str().contains("unknown option: --no-version"));
    assert(!err.str().contains("--no-no-version"));
}

void test_app_positional_and_choices() {
    App app("test-app");
    std::string boundInput;
    std::vector<int> boundExtras;
    auto& mode = app.opt<std::string>("mode", 'm', "Mode").choices({"fast", "slow"}).def("fast");
    auto& input = app.pos<std::string>("input", "Input file").choices({"in.txt", "alt.txt"}).def("alt.txt").required().bind(&boundInput);
    auto& extras = app.pos<int>("extra", "Extra numbers").many().bind_all(&boundExtras);

    const char* argv[] = {"test-app", "-m", "slow", "in.txt", "1", "2", "3"};
    assert(app.run(7, argv) == 0);
    assert(mode.value() == "slow");
    assert(input.value() == "in.txt" && boundInput == "in.txt");
    assert(extras.values().size() == 3 && extras.values()[2] == 3 && boundExtras == extras.values());
    assert(app.rest().empty());
    assert(!mode.assign_flag(false).has_value());
    assert(!input.assign_flag(false).has_value());

    std::ostringstream out;
    std::ostringstream err;
    const char* badPosChoice[] = {"test-app", "forbidden.txt"};
    assert(app.run(2, badPosChoice, out, err) == 1);
    assert(err.str().find("value not allowed: input") != std::string::npos);

    err.str({});
    const char* badChoice[] = {"test-app", "-m", "medium", "in.txt"};
    assert(app.run(4, badChoice, out, err) == 1);
    assert(err.str().find("value not allowed: -m") != std::string::npos);

    err.str({});
    const char* missingPositional[] = {"test-app", "--mode", "fast"};
    assert(app.run(3, missingPositional, out, err) == 1);
    assert(err.str().find("missing required argument: input") != std::string::npos);
}

void test_app_end_of_options() {
    App app("test-app");
    auto& flag = app.flag("verbose", 'v', "Verbose");
    auto& rest = app.pos<std::string>("args", "Passthrough").many();

    const char* argv[] = {"test-app", "-v", "--", "-v", "--nope", "plain"};
    assert(app.run(6, argv) == 0);
    assert(flag.value());
    assert(rest.values().size() == 3);
    assert(rest.values()[0] == "-v" && rest.values()[1] == "--nope");
}

void test_app_subcommands() {
    App app("git-like", "Subcommand test");
    app.version("2.0.0");

    auto& clone = app.sub("clone", "Clone a repo");
    auto& depth = clone.opt<int>("depth", 'd', "Depth").def(0);
    auto& url = clone.pos<std::string>("url", "Repo url").required();

    auto& remote = app.sub("remote", "Remote ops");
    auto& add = remote.sub("add", "Add remote");
    auto& remoteName = add.pos<std::string>("name", "Remote name").required();

    int cloneHits = 0;
    int addHits = 0;
    clone.on([&](galay::utils::Cmd&) { ++cloneHits; return 3; });
    add.on([&](galay::utils::Cmd&) { ++addHits; return 4; });

    const char* cloneArgv[] = {"git-like", "clone", "-d", "1", "http://repo"};
    assert(app.run(5, cloneArgv) == 3);
    assert(cloneHits == 1 && addHits == 0);
    assert(depth.value() == 1 && url.value() == "http://repo");

    const char* addArgv[] = {"git-like", "remote", "add", "origin"};
    assert(app.run(4, addArgv) == 4);
    assert(addHits == 1 && remoteName.value() == "origin");
    assert(app.selected().name() == "add");

    std::ostringstream out;
    std::ostringstream err;
    const char* unknownSub[] = {"git-like", "nosuch"};
    assert(app.run(2, unknownSub, out, err) == 1);
    assert(err.str().find("unknown subcommand: nosuch") != std::string::npos);
}

void test_app_help_and_version() {
    App app("helper", "Helper description");
    app.version("1.2.3", 'v');
    app.opt<int>("port", 'p', "Listen port").def(8080);
    app.flag("verbose", 'q', "Verbose");
    app.opt<std::string>("mode", "Mode").choices({"a", "b"});
    app.pos<std::string>("file", "Input file").required();
    app.sub("run", "Run it");

    std::ostringstream out;
    std::ostringstream err;
    const char* helpArgv[] = {"helper", "--help"};
    assert(app.run(2, helpArgv, out, err) == 0);

    const std::string help = out.str();
    assert(help.find("Usage: helper <command> [options] <file>") != std::string::npos);
    assert(help.find("Helper description") != std::string::npos);
    assert(help.find("Commands:") != std::string::npos);
    assert(help.find("Arguments:") != std::string::npos);
    assert(help.find("-p, --port <int>") != std::string::npos);
    assert(help.find("(default: 8080)") != std::string::npos);
    assert(help.find("{a|b}") != std::string::npos);
    assert(help.find("[required]") != std::string::npos);
    assert(help.find("--help") != std::string::npos);
    assert(help.find("-v, --version") != std::string::npos);
    // 帮助顺序必须与声明顺序一致
    assert(help.find("--port") < help.find("--verbose"));
    assert(help.find("--verbose") < help.find("--mode"));

    out.str({});
    const char* versionArgv[] = {"helper", "--version"};
    assert(app.run(2, versionArgv, out, err) == 0);
    assert(out.str() == "1.2.3\n");

    out.str({});
    const char* shortVersionArgv[] = {"helper", "-v"};
    assert(app.run(2, shortVersionArgv, out, err) == 0);
    assert(out.str() == "1.2.3\n");

    out.str({});
    const char* emptyArgv[] = {"helper"};
    assert(app.run(1, emptyArgv, out, err) == 0);
    assert(out.str().find("Usage: helper <command> [options] <file>") != std::string::npos);
}

void test_app_edge_cases() {
    // 子命令内出错时帮助应来自子命令
    {
        App app("git");
        auto& clone = app.sub("clone", "Clone repo");
        clone.opt<int>("depth", 'd', "Depth").def(0);
        std::ostringstream out;
        std::ostringstream err;
        const char* argv[] = {"git", "clone", "--nope"};
        assert(app.run(3, argv, out, err) == 1);
        assert(err.str().find("Usage: clone") != std::string::npos);
    }
    // 未声明版本时 --version 属于未知选项
    {
        App app("tool");
        std::ostringstream out;
        std::ostringstream err;
        const char* argv[] = {"tool", "--version"};
        assert(app.run(2, argv, out, err) == 1);
        assert(err.str().find("unknown option: --version") != std::string::npos);
    }
    // 用户占用 -h 时不再抢占为帮助
    {
        App app("tool");
        auto& host = app.opt<std::string>("host", 'h', "Host");
        const char* argv[] = {"tool", "-h", "localhost"};
        assert(app.run(3, argv) == 0);
        assert(host.value() == "localhost");
    }
    // 单个 "-" 按位置参数处理，负数取值不被误判为选项
    {
        App app("tool");
        auto& file = app.pos<std::string>("file", "File");
        auto& offset = app.opt<int>("offset", 'o', "Offset").def(0);
        const char* argv[] = {"tool", "--offset=-5", "-"};
        assert(app.run(3, argv) == 0);
        assert(file.value() == "-" && offset.value() == -5);
    }
    // 未被命名位置参数消费的剩余参数进 rest()
    {
        App app("tool");
        const char* argv[] = {"tool", "a", "b"};
        assert(app.run(3, argv) == 0);
        assert(app.rest().size() == 2 && app.rest()[1] == "b");
    }
    // 根命令带 many() 位置参数时，子命令仍可被识别
    {
        App app("tool");
        auto& files = app.pos<std::string>("files", "Files").many();
        auto& sub = app.sub("build", "Build");
        int hits = 0;
        sub.on([&](galay::utils::Cmd&) { ++hits; return 0; });

        const char* argv[] = {"tool", "build"};
        assert(app.run(2, argv) == 0);
        assert(hits == 1 && files.values().empty());

        const char* plain[] = {"tool", "a.txt", "b.txt"};
        assert(app.run(3, plain) == 0);
        assert(hits == 1 && files.values().size() == 2);
    }
    // 子命令 --help 不应先触发父命令的必选校验
    {
        App app("tool");
        app.opt<std::string>("name", 'n', "Name").required();
        auto& sub = app.sub("serve", "Serve");
        sub.opt<int>("port", 'p', "Port").def(80);
        std::ostringstream out;
        std::ostringstream err;
        const char* argv[] = {"tool", "serve", "--help"};
        assert(app.run(3, argv, out, err) == 0);
        assert(err.str().empty());
        assert(out.str().find("Usage: serve") != std::string::npos);
        assert(out.str().find("--port") != std::string::npos);
    }
    // 缺少必选参数时 --help 仍应正常输出
    {
        App app("tool");
        app.opt<std::string>("name", 'n', "Name").required();
        std::ostringstream out;
        std::ostringstream err;
        const char* argv[] = {"tool", "--help"};
        assert(app.run(2, argv, out, err) == 0);
        assert(err.str().empty());
        assert(out.str().find("Usage: tool") != std::string::npos);
    }
    // "--" 之后的 --help 属于普通取值，不触发帮助
    {
        App app("tool");
        auto& rest = app.pos<std::string>("rest", "Rest").many();
        std::ostringstream out;
        std::ostringstream err;
        const char* argv[] = {"tool", "--", "--help"};
        assert(app.run(3, argv, out, err) == 0);
        assert(out.str().empty());
        assert(rest.values().size() == 1 && rest.values()[0] == "--help");
    }
}

void test_app() {
    std::cout << "=== Testing App ===" << std::endl;

    test_app_basic();
    test_app_defaults_and_errors();
    test_app_flags_and_multi();
    test_app_positional_and_choices();
    test_app_end_of_options();
    test_app_subcommands();
    test_app_help_and_version();
    test_app_edge_cases();

    std::cout << "App tests passed!" << std::endl;
}

// ==================== Process Tests ====================

int main() {
    std::cout << "\n=== app_test ===" << std::endl;
    try {
        test_parser();
        test_parser_replacement_preserves_in_flight_factory();
        test_app();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Test failed with exception: " << e.what() << std::endl;
        return 1;
    }
}
