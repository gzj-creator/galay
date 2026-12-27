#include "test_common.hpp"
#include <limits>

void test_system() {
    std::cout << "=== Testing System ===" << std::endl;

    // File operations
    static std::atomic_uint64_t testPathCounter{0};
    const std::string testSuffix = std::to_string(Time::current_time_ns()) + "_" +
                                   std::to_string(testPathCounter.fetch_add(1));
    std::string testFile = "/tmp/galay_test_file_" + testSuffix + ".txt";
    assert(System::write_file(testFile, "Hello, World!"));
    assert(System::file_exists(testFile));

    auto content = System::read_file(testFile);
    assert(content.has_value());
    assert(*content == "Hello, World!");

    assert(System::file_size(testFile) == 13);
    assert(System::remove(testFile));
    assert(!System::file_exists(testFile));

    // Directory
    std::string testDir = "/tmp/galay_test_dir_" + testSuffix;
    assert(System::create_directory(testDir));
    assert(System::is_directory(testDir));
    assert(System::remove(testDir));

    // System info
    if (CPU::count() != std::thread::hardware_concurrency()) {
        std::cerr << "CPU::count must preserve the hardware concurrency hint\n";
        std::exit(1);
    }
    assert(!System::hostname().empty());
    assert(!System::current_dir().empty());

    std::cout << "  CPU count: " << CPU::count() << std::endl;
    std::cout << "  Hostname: " << System::hostname() << std::endl;

    // Edge cases for file operations
    // Reading non-existent file
    auto nonExistent = System::read_file("/tmp/non_existent_file.txt");
    assert(!nonExistent.has_value());

    // Writing empty content
    assert(System::write_file("/tmp/empty_file.txt", ""));
    assert(System::file_exists("/tmp/empty_file.txt"));
    assert(System::file_size("/tmp/empty_file.txt") == 0);
    System::remove("/tmp/empty_file.txt");

    // R1-11: System::check_address_type RFC 1123 / RFC 3696 & embedded-NUL validation
    using AddrType = System::AddressType;
    assert(System::check_address_type("127.0.0.1") == AddrType::IPv4);
    assert(System::check_address_type("255.255.255.255") == AddrType::IPv4);
    assert(System::check_address_type("::1") == AddrType::IPv6);
    assert(System::check_address_type("2001:db8::8a2e:370:7334") == AddrType::IPv6);
    assert(System::check_address_type("::ffff:192.0.2.128") == AddrType::IPv6);

    assert(System::check_address_type("localhost") == AddrType::Domain);
    assert(System::check_address_type("localhost.") == AddrType::Domain);
    assert(System::check_address_type("redis") == AddrType::Domain);
    assert(System::check_address_type("api-1.internal.example.com") == AddrType::Domain);
    assert(System::check_address_type("api-1.internal.example.com.") == AddrType::Domain);
    assert(System::check_address_type("1a.2b.3com") == AddrType::Domain);

    const std::string label63(63, 'a');
    assert(System::check_address_type(label63) == AddrType::Domain);
    const std::string label64(64, 'a');
    assert(System::check_address_type(label64) == AddrType::Invalid);

    // 253-char hostname (63 + 1 + 63 + 1 + 63 + 1 + 61 = 253) and 254-char FQDN with trailing '.'
    const std::string domain253 = label63 + "." + label63 + "." + label63 + "." + std::string(61, 'b');
    assert(domain253.size() == 253);
    assert(System::check_address_type(domain253) == AddrType::Domain);
    assert(System::check_address_type(domain253 + ".") == AddrType::Domain);
    const std::string domain254 = domain253 + "b";
    assert(domain254.size() == 254);
    assert(System::check_address_type(domain254) == AddrType::Invalid);
    assert(System::check_address_type(domain254 + ".") == AddrType::Invalid);

    assert(System::check_address_type("") == AddrType::Invalid);
    assert(System::check_address_type(".") == AddrType::Invalid);
    assert(System::check_address_type("..") == AddrType::Invalid);
    assert(System::check_address_type("...") == AddrType::Invalid);
    assert(System::check_address_type(".example.com") == AddrType::Invalid);
    assert(System::check_address_type("example..com") == AddrType::Invalid);
    assert(System::check_address_type("example.com..") == AddrType::Invalid);
    assert(System::check_address_type("-bad.example.com") == AddrType::Invalid);
    assert(System::check_address_type("bad-.example.com") == AddrType::Invalid);
    assert(System::check_address_type("-bad-.example.") == AddrType::Invalid);
    assert(System::check_address_type("999.999.999.999") == AddrType::Invalid);
    assert(System::check_address_type("127.0.0.1.") == AddrType::Invalid);
    assert(System::check_address_type("12345") == AddrType::Invalid);
    assert(System::check_address_type("host.123") == AddrType::Invalid);
    assert(System::check_address_type("bad_host.example.com") == AddrType::Invalid);
    assert(System::check_address_type(std::string_view("127.0.0.1\0evil", 14)) == AddrType::Invalid);
    assert(System::check_address_type(std::string_view("example.com\0evil", 16)) == AddrType::Invalid);
    assert(System::check_address_type(std::string_view("::1\0evil", 8)) == AddrType::Invalid);

    std::cout << "System tests passed!" << std::endl;
}

// ==================== Time Utility Tests ====================

void test_back_trace() {
    std::cout << "=== Testing BackTrace ===" << std::endl;

    auto frames = BackTrace::get_stack_trace(10, 0);
    assert(!frames.empty());

    std::string traceStr = BackTrace::get_stack_trace_string(5, 0);
    assert(!traceStr.empty());

    std::cout << "  Got " << frames.size() << " stack frames" << std::endl;
    std::cout << "BackTrace tests passed!" << std::endl;
}

// ==================== SignalHandler Tests ====================

void test_signal_handler() {
    std::cout << "=== Testing SignalHandler ===" << std::endl;

    auto& handler = SignalHandler::instance();

    bool signalReceived = false;
    handler.set_handler(SIGUSR1, [&signalReceived](int) {
        signalReceived = true;
    });

    assert(handler.has_handler(SIGUSR1));

    // Send signal to self
    raise(SIGUSR1);
    assert(signalReceived);

    handler.remove_handler(SIGUSR1);
    assert(!handler.has_handler(SIGUSR1));

    std::cout << "SignalHandler tests passed!" << std::endl;
}

// ==================== Pool Tests ====================

void test_process_priority_errors() {
    using galay::utils::ProcessPriorityError;

    const ProcessPriorityError errors[] = {
        ProcessPriorityError::kInvalidPriority,
        ProcessPriorityError::kPermissionDenied,
        ProcessPriorityError::kNotFound,
        ProcessPriorityError::kSystemError,
    };

    for (ProcessPriorityError error : errors) {
        assert(process_priority_error_string(error)[0] != '\0');
    }
}

void test_process_affinity() {
    ProcessId pid = Process::current_id();
    auto original = Process::cpu_affinity(pid);

#if !defined(_WIN32) && !defined(__linux__)
    if (original || original.error() != ProcessAffinityError::kUnsupported) {
        std::exit(1);
    }
#else
    if (!original || original->empty()) {
        std::exit(1);
    }

#if defined(__linux__)
    const auto current = CPU::cpu_affinity();
    if (!current || *current != *original) {
        std::cerr << "Process must enumerate the entire actual Linux mask\n";
        std::exit(1);
    }
#endif

    auto sameAffinity = Process::set_cpu_affinity(pid, *original);
    auto after = Process::cpu_affinity(pid);
    if (!sameAffinity || !after || *after != *original) {
        std::exit(1);
    }
#endif

    const std::array<unsigned int, 0> empty{};
    auto emptyResult = Process::set_cpu_affinity(pid, empty);
    if (emptyResult || emptyResult.error() != ProcessAffinityError::kEmptyCpuSet) {
        std::exit(1);
    }

    const std::array<unsigned int, 1> invalid{std::numeric_limits<unsigned>::max()};
    auto invalidResult = Process::set_cpu_affinity(pid, invalid);
#if defined(_WIN32) || defined(__linux__)
    if (invalidResult || invalidResult.error() != ProcessAffinityError::kInvalidCpu) {
        std::exit(1);
    }
#else
    if (invalidResult || invalidResult.error() != ProcessAffinityError::kUnsupported) {
        std::exit(1);
    }
#endif

    const ProcessAffinityError errors[] = {
        ProcessAffinityError::kEmptyCpuSet,
        ProcessAffinityError::kInvalidCpu,
        ProcessAffinityError::kPermissionDenied,
        ProcessAffinityError::kNotFound,
        ProcessAffinityError::kUnsupported,
        ProcessAffinityError::kSystemError,
    };
    for (ProcessAffinityError error : errors) {
        assert(process_affinity_error_string(error)[0] != '\0');
    }
}

void test_process() {
    std::cout << "=== Testing Process ===" << std::endl;

    // Current process info
    ProcessId pid = Process::current_id();
    assert(pid > 0);

    ProcessId ppid = Process::parent_id();
    assert(ppid > 0);

    std::cout << "  Current PID: " << pid << std::endl;
    std::cout << "  Parent PID: " << ppid << std::endl;

    // Execute command
    auto [status, output] = Process::execute_with_output("echo hello");
    assert(status.success());
    assert(output.find("hello") != std::string::npos);

    // Check if process is running
    assert(Process::is_running(pid));

    auto priority = Process::priority(pid);
    assert(priority.has_value());

    auto samePriority = Process::set_priority(pid, *priority);
    assert(samePriority.has_value());

    auto updatedPriority = Process::priority(pid);
    assert(updatedPriority.has_value());
    assert(*updatedPriority == *priority);

    auto invalidPriority = Process::set_priority(pid, 20);
    assert(!invalidPriority.has_value());
    assert(invalidPriority.error() == ProcessPriorityError::kInvalidPriority);

    test_process_priority_errors();
    test_process_affinity();

    std::cout << "Process tests passed!" << std::endl;
}

// ==================== TypeName Tests ====================

int main() {
    std::cout << "\n=== platform_test ===" << std::endl;
    try {
        test_system();
        test_back_trace();
        test_signal_handler();
        test_process();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Test failed with exception: " << e.what() << std::endl;
        return 1;
    }
}
