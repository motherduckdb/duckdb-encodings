#include "generated_encoded_function.hpp"

#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include "duckdb/common/exception/conversion_exception.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>

namespace duckdb {
namespace duckdb_encodings {

//! Index over a (sorted) conversion map: for every possible first byte, the single-byte entry that starts with it
//! (if any) and the contiguous range of multi-byte entries that start with it. This turns the per-byte binary search
//! over the whole table into a single array lookup for single-byte sequences (e.g. all of ASCII), and a search over
//! only the entries sharing the lead byte otherwise.
struct EncodingIndex {
	const map_entry_encoding *single[256] = {};
	uint32_t multi_begin[256] = {};
	uint32_t multi_end[256] = {};

	EncodingIndex(const map_entry_encoding *map, size_t map_size) {
		for (uint32_t i = 0; i < map_size; i++) {
			const auto &entry = map[i];
			const auto first = static_cast<uint8_t>(entry.key[0]);
			if (entry.key_len == 1) {
				single[first] = &entry;
				continue;
			}
			// The map is sorted by key, so all multi-byte entries with the same first byte are contiguous
			if (multi_end[first] == multi_begin[first]) {
				multi_begin[first] = i;
			}
			multi_end[first] = i + 1;
		}
	}

	bool HasMultiByte(uint8_t first) const {
		return multi_end[first] > multi_begin[first];
	}
};

//! Indexes are built on first use and shared by every encoding name registered for the same table (aliases)
static const EncodingIndex &GetIndex(const EncodingFunction &encoding_function) {
	static std::mutex lock;
	static std::unordered_map<const map_entry_encoding *, unique_ptr<EncodingIndex>> indexes;
	std::lock_guard<std::mutex> guard(lock);
	auto &index = indexes[encoding_function.conversion_map];
	if (!index) {
		index = make_uniq<EncodingIndex>(encoding_function.conversion_map, encoding_function.map_size);
	}
	return *index;
}

void GeneratedEncodedFunction::Decode(const EncodingFunction &encoding, const char *input, idx_t input_size,
                                      bool is_last, char *output, idx_t &consumed, idx_t &written) {
	const auto &index = GetIndex(encoding);
	const auto map = encoding.conversion_map;
	const idx_t lookup_bytes = encoding.lookup_bytes;
	idx_t pos = 0;
	idx_t out = 0;
	while (pos < input_size) {
		const idx_t available = input_size - pos;
		if (available < lookup_bytes && !is_last) {
			// Not enough bytes to check; the remaining bytes are carried over to the next buffer by the caller
			break;
		}
		const char *current = input + pos;
		const auto first = static_cast<uint8_t>(*current);
		// Prefer the longest matching byte sequence
		const map_entry_encoding *match = nullptr;
		idx_t match_len = 1;
		if (index.HasMultiByte(first)) {
			const auto candidates = map + index.multi_begin[first];
			const size_t candidate_count = index.multi_end[first] - index.multi_begin[first];
			for (idx_t len = std::min<idx_t>(lookup_bytes, available); len > 1; len--) {
				match = FindEntry(candidates, candidate_count, current, len);
				if (match) {
					match_len = len;
					break;
				}
			}
		}
		if (!match) {
			match = index.single[first];
		}
		if (!match) {
			// No mapping for this byte: pass it through unchanged
			output[out++] = *current;
			pos++;
			continue;
		}
		std::memcpy(output + out, match->value, match->value_len);
		out += match->value_len;
		pos += match_len;
	}
	consumed = pos;
	written = out;
}

//! The inverse of a conversion map: the entries sorted by their UTF-8 value, with a range per first byte. Of several
//! byte sequences that decode to the same value, the smallest is used.
struct ReverseIndex {
	vector<const map_entry_encoding *> entries;
	uint32_t begin[256] = {};
	uint32_t end[256] = {};
	idx_t max_value_len = 1;

	ReverseIndex(const map_entry_encoding *map, size_t map_size) {
		for (size_t i = 0; i < map_size; i++) {
			entries.push_back(&map[i]);
			max_value_len = std::max<idx_t>(max_value_len, map[i].value_len);
		}
		std::stable_sort(entries.begin(), entries.end(), [](const map_entry_encoding *a, const map_entry_encoding *b) {
			return GeneratedEncodedFunction::KeyLess(a->value, a->value_len, b->value, b->value_len);
		});
		for (uint32_t i = 0; i < entries.size(); i++) {
			const auto first = static_cast<uint8_t>(entries[i]->value[0]);
			if (end[first] == begin[first]) {
				begin[first] = i;
			}
			end[first] = i + 1;
		}
	}
};

static const ReverseIndex &GetReverseIndex(const EncodingFunction &encoding_function) {
	static std::mutex lock;
	static std::unordered_map<const map_entry_encoding *, unique_ptr<ReverseIndex>> indexes;
	std::lock_guard<std::mutex> guard(lock);
	auto &index = indexes[encoding_function.conversion_map];
	if (!index) {
		index = make_uniq<ReverseIndex>(encoding_function.conversion_map, encoding_function.map_size);
	}
	return *index;
}

void GeneratedEncodedFunction::Encode(const EncodingFunction &encoding, const char *input, idx_t input_size,
                                      char *output, idx_t &written) {
	const auto &index = GetReverseIndex(encoding);
	idx_t pos = 0;
	idx_t out = 0;
	while (pos < input_size) {
		const auto first = static_cast<uint8_t>(input[pos]);
		const auto bucket_begin = index.entries.begin() + index.begin[first];
		const auto bucket_end = index.entries.begin() + index.end[first];
		const map_entry_encoding *match = nullptr;
		// Prefer the longest matching UTF-8 sequence
		for (idx_t len = std::min<idx_t>(index.max_value_len, input_size - pos); len > 0 && !match; len--) {
			const auto it = std::lower_bound(bucket_begin, bucket_end, std::make_pair(input + pos, len),
			                                 [](const map_entry_encoding *entry, const std::pair<const char *, idx_t> &key) {
				                                 return KeyLess(entry->value, entry->value_len, key.first, key.second);
			                                 });
			if (it != bucket_end && (*it)->value_len == len && std::memcmp((*it)->value, input + pos, len) == 0) {
				match = *it;
			}
		}
		if (!match) {
			throw ConversionException("Could not encode the character at byte %llu in %s", pos, encoding.name);
		}
		std::memcpy(output + out, match->key, match->key_len);
		out += match->key_len;
		pos += match->value_len;
	}
	written = out;
}

static std::mutex &RegisteredLock() {
	static std::mutex lock;
	return lock;
}

static std::unordered_map<string, RegisteredEncoding> &Registered() {
	static std::unordered_map<string, RegisteredEncoding> registered;
	return registered;
}

RegisteredEncoding GetRegisteredEncoding(const string &lowercase_name) {
	std::lock_guard<std::mutex> guard(RegisteredLock());
	auto entry = Registered().find(lowercase_name);
	return entry == Registered().end() ? RegisteredEncoding() : entry->second;
}

void DBConfig::RegisterEncodeFunction(const EncodingFunction &function) const {
	auto table = make_shared_ptr<EncodingFunction>(function);
	duckdb::decode_t decode = [table](const char *input, idx_t input_size, bool is_last, char *output,
	                                  idx_t &consumed, idx_t &written) {
		table->decode(*table, input, input_size, is_last, output, consumed, written);
	};
	duckdb::encode_t encode = [table](const char *input, idx_t input_size, char *output, idx_t &written) {
		GeneratedEncodedFunction::Encode(*table, input, input_size, output, written);
	};
	CreateScalarFunctionInfo info(duckdb::EncodingFunction::Create(function.name, decode, encode, function.lookup_bytes,
	                                                               function.max_output_bytes));
	duckdb::EncodingFunction::SetSchema(info);
	loader.RegisterFunction(std::move(info));
	std::lock_guard<std::mutex> guard(RegisteredLock());
	Registered()[StringUtil::Lower(function.name)] = {function.max_output_bytes, function.map_size};
}

bool GeneratedEncodedFunction::KeyLess(const char *a, size_t a_len, const char *b, size_t b_len) {
	const size_t min_len = std::min(a_len, b_len);
	const int cmp = std::memcmp(a, b, min_len);
	if (cmp != 0) {
		return cmp < 0;
	}
	return a_len < b_len;
}

struct MapEntryComparator {
	bool operator()(const map_entry_encoding &entry, const std::pair<const char *, size_t> &key) const {
		return GeneratedEncodedFunction::KeyLess(entry.key, entry.key_len, key.first, key.second);
	}
};

const map_entry_encoding *GeneratedEncodedFunction::FindEntry(const map_entry_encoding *map, size_t map_size,
                                                              const char *search_key, size_t search_len) {
	const auto it =
	    std::lower_bound(map, map + map_size, std::make_pair(search_key, search_len), MapEntryComparator {});
	if (it != map + map_size && it->key_len == search_len && std::memcmp(it->key, search_key, search_len) == 0) {
		return it;
	}
	return nullptr;
}

} // namespace duckdb_encodings

} // namespace duckdb
