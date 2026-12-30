#include "test_common.hpp"

#include <cstdint>
#include <limits>
#include <stdexcept>

template<typename Filter>
concept HasPreciseContains = requires(Filter filter) {
    filter.contains(1);
};

uint64_t stable_bloom_test_hash(uint64_t value) {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

void test_trie_tree() {
    std::cout << "=== Testing TrieTree ===" << std::endl;

    TrieTree trie;

    trie.add("hello");
    trie.add("help");
    trie.add("world");
    trie.add("hello"); // Duplicate

    assert(trie.size() == 3);
    assert(trie.contains("hello"));
    assert(trie.contains("help"));
    assert(!trie.contains("hel"));

    assert(trie.starts_with("hel"));
    assert(trie.starts_with("wor"));
    assert(!trie.starts_with("xyz"));

    assert(trie.query("hello") == 2); // Added twice
    assert(trie.query("help") == 1);

    auto words = trie.get_words_with_prefix("hel");
    assert(words.size() == 2);

    assert(trie.remove("hello"));
    assert(!trie.contains("hello"));
    assert(trie.size() == 2);

    // Zero-copy non-NUL-terminated string_view queries/inserts/removes & prefix-vs-leaf remove boundaries
    const std::string backing = "xx_help_yy_hel_zz_helium_ww";
    const std::string_view sv_help(backing.data() + 3, 4);    // "help"
    const std::string_view sv_hel(backing.data() + 11, 3);    // "hel"
    const std::string_view sv_helium(backing.data() + 18, 6); // "helium"
    const std::string_view sv_he(backing.data() + 3, 2);      // "he"

    assert(trie.contains(sv_help));
    assert(!trie.contains(sv_hel));
    assert(!trie.remove(sv_hel)); // Removing non-terminal prefix must not disturb "help"
    assert(trie.size() == 2 && trie.contains(sv_help));

    trie.add(sv_hel);
    trie.add(sv_helium);
    assert(trie.size() == 4);
    assert(trie.contains(sv_hel) && trie.contains(sv_helium));
    assert(trie.starts_with(sv_he));
    assert(trie.query(sv_hel) == 1);

    auto he_words = trie.get_words_with_prefix(sv_he);
    std::sort(he_words.begin(), he_words.end());
    assert((he_words == std::vector<std::string>{"hel", "helium", "help"}));

    // Removing internal word "hel" must keep "help" and "helium"
    assert(trie.remove(sv_hel));
    assert(!trie.contains(sv_hel) && trie.contains(sv_help) && trie.contains(sv_helium));
    assert(trie.size() == 3);

    // Removing all remaining words empties the trie cleanly
    assert(trie.remove(sv_help));
    assert(trie.remove(sv_helium));
    assert(trie.remove(std::string_view("world")));
    assert(trie.empty() && trie.size() == 0);
    assert(trie.get_all_words().empty());

    std::cout << "TrieTree tests passed!" << std::endl;
}

// ==================== Huffman Tests ====================

void test_huffman() {
    std::cout << "=== Testing Huffman ===" << std::endl;

    // Build table from data
    std::vector<char> data = {'a', 'a', 'a', 'b', 'b', 'c'};
    auto table_res = HuffmanBuilder<char>::build_from_data(data);
    assert(table_res.has_value());
    auto table = std::move(*table_res);

    assert(table.size() == 3);
    assert(table.has_symbol('a'));
    assert(table.has_symbol('b'));
    assert(table.has_symbol('c'));

    // encode
    HuffmanEncoder<char> encoder(table);
    assert(encoder.encode(data).has_value());
    auto encoded = encoder.finish();

    // decode without passing symbolCount: must NOT emit spurious symbols from trailing zero padding!
    HuffmanDecoder<char> decoder(table);
    auto decoded_res = decoder.decode(encoded);
    assert(decoded_res.has_value());
    assert(*decoded_res == data);

    // >32-bit code support (up to 64 bits)
    HuffmanTable<int> deep_table;
    assert(deep_table.add_code(1, 0b0ULL, 1).has_value());
    assert(deep_table.add_code(2, (uint64_t{0xFFFFFFFFFULL} << 1) | 1ULL, 37).has_value());
    assert(!deep_table.add_code(3, 0, 65).has_value());
    HuffmanEncoder<int> deep_enc(deep_table);
    assert(deep_enc.encode(std::vector<int>{2, 1, 2}).has_value());
    auto deep_encoded = deep_enc.finish();
    HuffmanDecoder<int> deep_dec(deep_table);
    auto deep_decoded = deep_dec.decode(deep_encoded);
    assert(deep_decoded.has_value());
    assert((*deep_decoded == std::vector<int>{2, 1, 2}));

    std::cout << "Huffman tests passed!" << std::endl;
}

// ==================== MVCC Tests ====================

void test_mvcc() {
    std::cout << "=== Testing MVCC ===" << std::endl;

    Mvcc<std::string> mvcc;

    // Put values
    Version v1 = mvcc.put_value("value1");
    assert(v1 == 1);

    Version v2 = mvcc.put_value("value2");
    assert(v2 == 2);

    // Read current
    auto current = mvcc.get_current_value();
    assert(current != nullptr);
    assert(*current == "value2");

    // Read by version
    auto val1 = mvcc.get_value(v1);
    assert(val1 != nullptr);
    assert(*val1 == "value1");

    // Snapshot
    Snapshot snapshot(v1);
    auto snapshotVal = snapshot.read(mvcc);
    assert(snapshotVal != nullptr);
    assert(*snapshotVal == "value1");

    // Transaction
    Transaction<std::string> txn(mvcc);
    auto readVal = txn.read();
    assert(readVal != nullptr);
    assert(*readVal == "value2");

    txn.write(std::make_unique<std::string>("value3"));
    assert(txn.commit());
    assert(*mvcc.get_current_value() == "value3");

    // GC must keep existing shared_ptr snapshots alive without UAF
    assert(mvcc.version_count() == 3);
    mvcc.gc(1);
    assert(mvcc.version_count() == 1);
    assert(*val1 == "value1");
    assert(*snapshotVal == "value1");

    Mvcc<std::string> cleared;
    const auto original = cleared.put_value("before");
    Transaction<std::string> stale(cleared);
    cleared.clear();
    const auto replacement = cleared.put_value("after");
    stale.write(std::make_unique<std::string>("stale"));
    assert(replacement > original);
    assert(!stale.read());
    assert(!stale.commit());
    assert(*cleared.get_current_value() == "after");

    std::cout << "MVCC tests passed!" << std::endl;
}

// ==================== Bloom Filter Tests ====================

void test_bloom_filter() {
    std::cout << "=== Testing BloomFilter ===" << std::endl;

    static_assert(!HasPreciseContains<BloomFilter<int>>);

    auto minFilterRes = BloomFilter<int>::create(1);
    assert(minFilterRes.has_value());
    auto minFilter = std::move(*minFilterRes);
    assert(minFilter.bit_count() == BloomFilter<int>::kBitsPerBlock);
    assert(minFilter.block_count() == 1);
    assert(minFilter.hash_count() == BloomFilter<int>::kHashCount);

    auto roundedFilterRes = BloomFilter<int>::create(BloomFilter<int>::kBitsPerBlock + 1);
    assert(roundedFilterRes.has_value());
    auto roundedFilter = std::move(*roundedFilterRes);
    assert(roundedFilter.bit_count() == BloomFilter<int>::kBitsPerBlock * 2);
    assert(roundedFilter.block_count() == 2);

    auto filterRes = BloomFilter<std::string>::from_expected_items(128, 0.01);
    assert(filterRes.has_value());
    auto filter = std::move(*filterRes);
    assert(filter.bit_count() >= 256);
    assert(filter.bit_count() % BloomFilter<std::string>::kBitsPerBlock == 0);
    assert(filter.block_count() > 0);
    assert(filter.hash_count() == 8);
    assert(filter.empty());
    assert(filter.insertion_count() == 0);

    assert(!filter.possibly_contains("alpha"));
    filter.add("alpha");
    filter.add("beta");
    filter.add("alpha");

    assert(!filter.empty());
    assert(filter.insertion_count() == 3);
    assert(filter.possibly_contains("alpha"));
    assert(filter.possibly_contains("beta"));

    filter.clear();
    assert(filter.empty());
    assert(filter.insertion_count() == 0);
    assert(!filter.possibly_contains("alpha"));
    assert(!filter.possibly_contains("beta"));

    auto hashFilterRes = BloomFilter<uint64_t>::create(256);
    assert(hashFilterRes.has_value());
    auto hashFilter = std::move(*hashFilterRes);
    hashFilter.add_hash(0x123456789abcdef0ULL);
    assert(hashFilter.possibly_contains_hash(0x123456789abcdef0ULL));
    assert(!hashFilter.possibly_contains_hash(0xfedcba9876543210ULL));

    const auto invalidExpected = BloomFilter<int>::from_expected_items(0, 0.01);
    assert(!invalidExpected.has_value());
    assert(invalidExpected.error() == BloomFilterError::kZeroExpectedItems);

    const auto invalidFpr = BloomFilter<int>::from_expected_items(10, 1.0);
    assert(!invalidFpr.has_value());
    assert(invalidFpr.error() == BloomFilterError::kInvalidFalsePositiveRate);

    const auto invalidZeroBits = BloomFilter<int>::create(0);
    assert(!invalidZeroBits.has_value());
    assert(invalidZeroBits.error() == BloomFilterError::kZeroBitCount);

    const auto invalidZeroFpr = BloomFilter<int>::bit_count_for_expected_items(10, 0.0);
    assert(!invalidZeroFpr.has_value());
    assert(invalidZeroFpr.error() == BloomFilterError::kInvalidFalsePositiveRate);

    const auto invalidNanFpr = BloomFilter<int>::bit_count_for_expected_items(
        10, std::numeric_limits<double>::quiet_NaN());
    assert(!invalidNanFpr.has_value());
    assert(invalidNanFpr.error() == BloomFilterError::kInvalidFalsePositiveRate);

    constexpr size_t stressItems = 50000;
    auto stressFilterRes = BloomFilter<uint64_t>::from_expected_items(stressItems, 0.01);
    assert(stressFilterRes.has_value());
    auto stressFilter = std::move(*stressFilterRes);
    // Verify next_power_of_two bloat is removed (50k items @ 1% is ~490k bits, well below 1 MiB = 8388608 bits)
    assert(stressFilter.bit_count() < 600000);
    std::vector<uint64_t> inserted;
    inserted.reserve(stressItems);

    for (uint64_t i = 0; i < stressItems; ++i) {
        const uint64_t hash = stable_bloom_test_hash(i);
        inserted.push_back(hash);
        stressFilter.add_hash(hash);
    }
    assert(stressFilter.insertion_count() == stressItems);

    for (uint64_t hash : inserted) {
        assert(stressFilter.possibly_contains_hash(hash));
    }

    size_t falsePositives = 0;
    for (uint64_t i = 0; i < stressItems; ++i) {
        const uint64_t hash = stable_bloom_test_hash(i + 1000000ULL);
        if (stressFilter.possibly_contains_hash(hash)) {
            ++falsePositives;
        }
    }
    assert(falsePositives < stressItems / 20);

    std::cout << "BloomFilter tests passed!" << std::endl;
}

// ==================== Parser Tests ====================

int main() {
    std::cout << "\n=== data_test ===" << std::endl;
    try {
        test_trie_tree();
        test_huffman();
        test_mvcc();
        test_bloom_filter();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Test failed with exception: " << e.what() << std::endl;
        return 1;
    }
}
