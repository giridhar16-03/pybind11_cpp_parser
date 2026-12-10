%%writefile /kaggle/working/parser.cpp
#ifdef _WIN32
  #define NOMINMAX
  #include <windows.h>
#else
  #include <fcntl.h>
  #include <sys/mman.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace py = pybind11;

// ============================================================================
// Cross-Platform Memory-Mapped File (Windows + Linux/Kaggle)
// ============================================================================
struct MappedFile {
    const char* data = nullptr;
    size_t size = 0;

#ifdef _WIN32
    HANDLE hFile = INVALID_HANDLE_VALUE;
    HANDLE hMap = nullptr;

    explicit MappedFile(const std::filesystem::path& path) {
        hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE)
            throw std::runtime_error("Cannot open file: " + path.string());

        LARGE_INTEGER li;
        if (!GetFileSizeEx(hFile, &li)) {
            CloseHandle(hFile);
            throw std::runtime_error("Cannot get file size: " + path.string());
        }
        size = static_cast<size_t>(li.QuadPart);
        if (size == 0) return;

        hMap = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!hMap) {
            CloseHandle(hFile);
            throw std::runtime_error("CreateFileMappingW failed");
        }
        data = static_cast<const char*>(MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0));
        if (!data) {
            CloseHandle(hMap);
            CloseHandle(hFile);
            throw std::runtime_error("MapViewOfFile failed");
        }
    }

    ~MappedFile() {
        if (data) UnmapViewOfFile(data);
        if (hMap) CloseHandle(hMap);
        if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
    }
#else
    int fd = -1;

    explicit MappedFile(const std::filesystem::path& path) {
        fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0)
            throw std::runtime_error("Cannot open file: " + path.string());

        struct stat st{};
        if (::fstat(fd, &st) < 0) {
            ::close(fd);
            throw std::runtime_error("Cannot get file size: " + path.string());
        }
        size = static_cast<size_t>(st.st_size);
        if (size == 0) return;

        void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (mapped == MAP_FAILED) {
            ::close(fd);
            throw std::runtime_error("mmap failed");
        }
        ::madvise(mapped, size, MADV_SEQUENTIAL);
        data = static_cast<const char*>(mapped);
    }

    ~MappedFile() {
        if (data && size > 0) ::munmap(const_cast<char*>(data), size);
        if (fd >= 0) ::close(fd);
    }
#endif

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
};

// ============================================================================
// Ultra-Fast Inline Number Parsers (with std::from_chars fallback)
// ============================================================================
enum class ColType { UNKNOWN = 0, BOOL = 1, INT64 = 2, FLOAT64 = 3, STRING = 4 };

static constexpr double POW10_INV[16] = {
    1.0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7,
    1e-8, 1e-9, 1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15
};

static inline std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

static inline bool is_null_token(std::string_view s) {
    return s.empty() || s == "NA" || s == "N/A" || s == "null" ||
           s == "NULL" || s == "NaN" || s == "nan" || s == "None";
}

static inline bool try_parse_bool(std::string_view s, uint8_t& out) {
    if (s == "true" || s == "True" || s == "TRUE")   { out = 1; return true; }
    if (s == "false" || s == "False" || s == "FALSE") { out = 0; return true; }
    return false;
}

static inline bool try_parse_int64(std::string_view s, int64_t& out) {
    size_t n = s.size();
    if (n == 0) return false;
    const char* p = s.data();
    const char* end = p + n;

    bool neg = false;
    if (*p == '-') { neg = true; ++p; }
    else if (*p == '+') { ++p; }

    size_t digits = static_cast<size_t>(end - p);
    if (digits == 0) return false;

    if (digits <= 18) {
        int64_t val = 0;
        while (p < end) {
            unsigned d = static_cast<unsigned>(*p - '0');
            if (d > 9) return false;
            val = val * 10 + static_cast<int64_t>(d);
            ++p;
        }
        out = neg ? -val : val;
        return true;
    }

    auto [ptr, ec] = std::from_chars(s.data(), s.data() + n, out);
    return ec == std::errc() && ptr == s.data() + n;
}

static inline bool try_parse_double(std::string_view s, double& out) {
    size_t n = s.size();
    if (n == 0) return false;
    const char* p = s.data();
    const char* end = p + n;

    bool neg = false;
    if (*p == '-') { neg = true; ++p; }
    else if (*p == '+') { ++p; }
    if (p >= end) return false;

    uint64_t mantissa = 0;
    int total_digits = 0;
    int frac_digits = 0;
    bool seen_dot = false;
    bool fast_ok = true;

    const char* q = p;
    while (q < end) {
        char c = *q;
        if (c >= '0' && c <= '9') {
            if (++total_digits > 15) { fast_ok = false; break; }
            mantissa = mantissa * 10 + static_cast<uint64_t>(c - '0');
            if (seen_dot) ++frac_digits;
        } else if (c == '.' && !seen_dot) {
            seen_dot = true;
        } else {
            fast_ok = false;
            break;
        }
        ++q;
    }

    if (fast_ok && total_digits > 0 && frac_digits < 16) {
        double val = static_cast<double>(mantissa) * POW10_INV[frac_digits];
        out = neg ? -val : val;
        return true;
    }

    auto [ptr, ec] = std::from_chars(s.data(), s.data() + n, out);
    return ec == std::errc() && ptr == s.data() + n;
}

// ============================================================================
// Zero-Allocation RFC 4180 Row Tokenizer
// ============================================================================
struct RowBuffer {
    std::vector<std::string_view> views;
    std::deque<std::string> scratch;
};

static inline bool read_row(const char*& p, const char* end, char delim, RowBuffer& row) {
    row.views.clear();
    if (!row.scratch.empty()) row.scratch.clear();
    if (p >= end) return false;

    while (p < end) {
        if (*p == '"') {
            ++p;
            const char* start = p;
            bool has_escaped = false;
            while (p < end) {
                if (*p == '"') {
                    if (p + 1 < end && *(p + 1) == '"') {
                        has_escaped = true;
                        p += 2;
                    } else {
                        break;
                    }
                } else {
                    ++p;
                }
            }
            const char* stop = p;
            if (p < end && *p == '"') ++p;

            if (!has_escaped) {
                row.views.emplace_back(start, static_cast<size_t>(stop - start));
            } else {
                std::string& buf = row.scratch.emplace_back();
                buf.reserve(static_cast<size_t>(stop - start));
                for (const char* q = start; q < stop; ++q) {
                    buf.push_back(*q);
                    if (*q == '"' && q + 1 < stop && *(q + 1) == '"') ++q;
                }
                row.views.emplace_back(buf);
            }
            while (p < end && *p != delim && *p != '\n') ++p;
        } else {
            const char* start = p;
            while (p < end && *p != delim && *p != '\n') ++p;
            const char* stop = p;
            if (stop > start && *(stop - 1) == '\r') --stop;
            row.views.emplace_back(start, static_cast<size_t>(stop - start));
        }

        if (p < end && *p == delim) {
            ++p;
            if (p == end || *p == '\n') {
                row.views.emplace_back();
                if (p < end && *p == '\n') ++p;
                break;
            }
        } else {
            if (p < end && *p == '\n') ++p;
            break;
        }
    }
    return true;
}

// ============================================================================
// Dynamic Column with Automatic Dictionary (Categorical) Encoding for Strings
// ============================================================================
static constexpr size_t MAX_CAT_CARDINALITY = 4096;

struct Column {
    std::string name;
    ColType type = ColType::UNKNOWN;

    std::vector<uint8_t> b_data;
    std::vector<int64_t> i_data;
    std::vector<double> d_data;

    bool is_categorical = true;
    std::vector<int32_t> cat_codes;
    std::deque<std::string> cat_dict;
    std::unordered_map<std::string_view, int32_t> cat_map;
    std::vector<std::string> s_data;

    void reserve_for_type(size_t n) {
        if (type == ColType::BOOL)         b_data.reserve(n);
        else if (type == ColType::INT64)   i_data.reserve(n);
        else if (type == ColType::FLOAT64) d_data.reserve(n);
        else if (type == ColType::STRING) {
            if (is_categorical) cat_codes.reserve(n);
            else s_data.reserve(n);
        }
    }

    size_t size() const {
        if (type == ColType::BOOL)    return b_data.size();
        if (type == ColType::INT64)   return i_data.size();
        if (type == ColType::FLOAT64) return d_data.size();
        return is_categorical ? cat_codes.size() : s_data.size();
    }

    void materialize_strings() {
        if (!is_categorical) return;
        s_data.reserve(cat_codes.size());
        for (int32_t code : cat_codes) {
            if (code < 0) s_data.emplace_back();
            else s_data.push_back(cat_dict[static_cast<size_t>(code)]);
        }
        cat_codes.clear(); cat_codes.shrink_to_fit();
        cat_dict.clear();
        cat_map.clear();
        is_categorical = false;
    }

    void push_string(std::string_view sv, bool is_null) {
        if (is_categorical) {
            if (is_null) {
                cat_codes.push_back(-1);
                return;
            }
            auto it = cat_map.find(sv);
            if (it != cat_map.end()) {
                cat_codes.push_back(it->second);
                return;
            }
            if (cat_dict.size() < MAX_CAT_CARDINALITY) {
                int32_t id = static_cast<int32_t>(cat_dict.size());
                const std::string& stored = cat_dict.emplace_back(sv);
                cat_map.emplace(std::string_view(stored), id);
                cat_codes.push_back(id);
                return;
            }
            materialize_strings();
        }
        if (is_null) s_data.emplace_back();
        else s_data.emplace_back(sv);
    }

    void promote_to(ColType target) {
        if (type == target) return;

        if (target == ColType::FLOAT64 && type == ColType::INT64) {
            d_data.reserve(i_data.size());
            for (int64_t v : i_data) d_data.push_back(static_cast<double>(v));
            i_data.clear(); i_data.shrink_to_fit();
        } else if (target == ColType::STRING) {
            is_categorical = false;
            if (type == ColType::BOOL) {
                s_data.reserve(b_data.size());
                for (uint8_t v : b_data) s_data.emplace_back(v ? "True" : "False");
                b_data.clear(); b_data.shrink_to_fit();
            } else if (type == ColType::INT64) {
                s_data.reserve(i_data.size());
                for (int64_t v : i_data) s_data.push_back(std::to_string(v));
                i_data.clear(); i_data.shrink_to_fit();
            } else if (type == ColType::FLOAT64) {
                s_data.reserve(d_data.size());
                for (double v : d_data) s_data.push_back(std::isnan(v) ? std::string() : std::to_string(v));
                d_data.clear(); d_data.shrink_to_fit();
            }
        }
        type = target;
    }

    void push_null() {
        if (type == ColType::INT64) promote_to(ColType::FLOAT64);
        if (type == ColType::FLOAT64) {
            d_data.push_back(std::numeric_limits<double>::quiet_NaN());
        } else if (type == ColType::STRING) {
            push_string({}, true);
        } else if (type == ColType::BOOL) {
            promote_to(ColType::STRING);
            push_string({}, true);
        } else {
            type = ColType::FLOAT64;
            d_data.push_back(std::numeric_limits<double>::quiet_NaN());
        }
    }

    inline void push_value(std::string_view raw) {
        std::string_view sv = trim(raw);
        if (sv.empty()) { push_null(); return; }

        if (type == ColType::INT64) {
            int64_t v;
            if (try_parse_int64(sv, v)) { i_data.push_back(v); return; }
            if (is_null_token(sv)) { push_null(); return; }
            double d;
            if (try_parse_double(sv, d)) { promote_to(ColType::FLOAT64); d_data.push_back(d); return; }
            promote_to(ColType::STRING);
            push_string(raw, false);
            return;
        }
        if (type == ColType::FLOAT64) {
            double d;
            if (try_parse_double(sv, d)) { d_data.push_back(d); return; }
            if (is_null_token(sv)) { push_null(); return; }
            promote_to(ColType::STRING);
            push_string(raw, false);
            return;
        }
        if (type == ColType::BOOL) {
            uint8_t b;
            if (try_parse_bool(sv, b)) { b_data.push_back(b); return; }
            if (is_null_token(sv)) { push_null(); return; }
            promote_to(ColType::STRING);
            push_string(raw, false);
            return;
        }
        push_string(raw, is_null_token(sv));
    }
};

// ============================================================================
// Zero-Copy std::vector<T> -> py::array_t<T>
// ============================================================================
template <typename T>
static py::array_t<T> vector_to_numpy(std::vector<T>&& vec) {
    auto* heap_vec = new std::vector<T>(std::move(vec));
    py::capsule free_when_done(heap_vec, [](void* f) {
        delete reinterpret_cast<std::vector<T>*>(f);
    });
    return py::array_t<T>(
        {heap_vec->size()},
        {sizeof(T)},
        heap_vec->data(),
        free_when_done
    );
}

// ============================================================================
// Main Entry Point: Multithreaded fastparser.read_csv()
// ============================================================================
py::dict read_csv(const std::filesystem::path& filepath,
                  char delimiter = ',',
                  size_t sample_rows = 1000,
                  unsigned int n_threads = 0) {
    std::vector<Column> columns;

    {
        py::gil_scoped_release release;

        MappedFile file(filepath);
        if (file.size > 0) {
            const char* p = file.data;
            const char* end = file.data + file.size;

            if (file.size >= 3 &&
                static_cast<unsigned char>(p[0]) == 0xEF &&
                static_cast<unsigned char>(p[1]) == 0xBB &&
                static_cast<unsigned char>(p[2]) == 0xBF) {
                p += 3;
            }

            RowBuffer header_row;
            if (read_row(p, end, delimiter, header_row)) {
                size_t num_cols = header_row.views.size();
                columns.resize(num_cols);
                std::unordered_map<std::string, int> name_counts;

                for (size_t i = 0; i < num_cols; ++i) {
                    std::string_view clean = trim(header_row.views[i]);
                    std::string base = clean.empty()
                        ? ("Unnamed: " + std::to_string(i))
                        : std::string(clean);
                    int count = name_counts[base]++;
                    columns[i].name = (count == 0) ? base : (base + "." + std::to_string(count));
                }

                const char* data_start = p;

                // Schema Inference (Sample Pass)
                const char* sp = data_start;
                RowBuffer sample_row;
                size_t sampled = 0;
                while (sampled < sample_rows && read_row(sp, end, delimiter, sample_row)) {
                    if (sample_row.views.size() == 1 && sample_row.views[0].empty()) continue;

                    size_t limit = std::min(sample_row.views.size(), num_cols);
                    for (size_t i = 0; i < limit; ++i) {
                        std::string_view sv = trim(sample_row.views[i]);
                        if (is_null_token(sv)) continue;

                        ColType& t = columns[i].type;
                        uint8_t b; int64_t iv; double dv;

                        if (t == ColType::UNKNOWN) {
                            if (try_parse_bool(sv, b))         t = ColType::BOOL;
                            else if (try_parse_int64(sv, iv))  t = ColType::INT64;
                            else if (try_parse_double(sv, dv)) t = ColType::FLOAT64;
                            else                               t = ColType::STRING;
                        } else if (t == ColType::BOOL && !try_parse_bool(sv, b)) {
                            t = ColType::STRING;
                        } else if (t == ColType::INT64 && !try_parse_int64(sv, iv)) {
                            t = try_parse_double(sv, dv) ? ColType::FLOAT64 : ColType::STRING;
                        } else if (t == ColType::FLOAT64 && !try_parse_double(sv, dv)) {
                            t = ColType::STRING;
                        }
                    }
                    ++sampled;
                }

                size_t est_rows = 0;
                if (sampled > 0 && sp > data_start) {
                    size_t sample_bytes = static_cast<size_t>(sp - data_start);
                    size_t total_bytes = static_cast<size_t>(end - data_start);
                    est_rows = static_cast<size_t>((static_cast<double>(total_bytes) / sample_bytes) * sampled * 1.05);
                }

                for (auto& col : columns) {
                    if (col.type == ColType::UNKNOWN) col.type = ColType::STRING;
                }

                size_t data_size = static_cast<size_t>(end - data_start);
                unsigned int num_threads = (n_threads > 0) ? n_threads : std::thread::hardware_concurrency();
                if (num_threads == 0) num_threads = 4;
                if (data_size < 256 * 1024) num_threads = 1;

                if (num_threads == 1) {
                    for (auto& col : columns) {
                        if (est_rows > 0) col.reserve_for_type(est_rows);
                    }
                    RowBuffer row;
                    row.views.reserve(num_cols);
                    p = data_start;
                    while (read_row(p, end, delimiter, row)) {
                        if (row.views.size() == 1 && row.views[0].empty()) continue;
                        for (size_t i = 0; i < num_cols; ++i) {
                            std::string_view val = (i < row.views.size()) ? row.views[i] : std::string_view{};
                            columns[i].push_value(val);
                        }
                    }
                } else {
                    std::vector<const char*> boundaries(num_threads + 1);
                    boundaries[0] = data_start;
                    boundaries[num_threads] = end;
                    size_t chunk_size = data_size / num_threads;

                    for (unsigned int t = 1; t < num_threads; ++t) {
                        const char* bp = data_start + t * chunk_size;
                        while (bp < end && *bp != '\n') ++bp;
                        if (bp < end) ++bp;
                        boundaries[t] = bp;
                    }

                    std::vector<std::vector<Column>> thread_cols(num_threads);
                    size_t est_per_thread = (est_rows / num_threads) + 64;
                    for (unsigned int t = 0; t < num_threads; ++t) {
                        thread_cols[t].resize(num_cols);
                        for (size_t c = 0; c < num_cols; ++c) {
                            thread_cols[t][c].type = columns[c].type;
                            thread_cols[t][c].reserve_for_type(est_per_thread);
                        }
                    }

                    std::vector<std::thread> workers;
                    std::vector<std::exception_ptr> errors(num_threads, nullptr);
                    workers.reserve(num_threads);

                    for (unsigned int t = 0; t < num_threads; ++t) {
                        workers.emplace_back([&, t]() {
                            try {
                                const char* cp = boundaries[t];
                                const char* cend = boundaries[t + 1];
                                RowBuffer row;
                                row.views.reserve(num_cols);
                                auto& local_cols = thread_cols[t];

                                while (cp < cend && read_row(cp, cend, delimiter, row)) {
                                    if (row.views.size() == 1 && row.views[0].empty()) continue;
                                    for (size_t i = 0; i < num_cols; ++i) {
                                        std::string_view val = (i < row.views.size()) ? row.views[i] : std::string_view{};
                                        local_cols[i].push_value(val);
                                    }
                                }
                            } catch (...) {
                                errors[t] = std::current_exception();
                            }
                        });
                    }

                    for (auto& w : workers) w.join();
                    for (auto& err : errors) if (err) std::rethrow_exception(err);

                    // Fast memcpy merge in chunk order
                    for (size_t c = 0; c < num_cols; ++c) {
                        ColType final_type = ColType::UNKNOWN;
                        bool all_cat = true;
                        for (unsigned int t = 0; t < num_threads; ++t) {
                            if (thread_cols[t][c].type > final_type)
                                final_type = thread_cols[t][c].type;
                            if (!thread_cols[t][c].is_categorical)
                                all_cat = false;
                        }

                        size_t total_rows = 0;
                        for (unsigned int t = 0; t < num_threads; ++t) {
                            thread_cols[t][c].promote_to(final_type);
                            if (final_type == ColType::STRING && !all_cat) {
                                thread_cols[t][c].materialize_strings();
                            }
                            total_rows += thread_cols[t][c].size();
                        }

                        columns[c].type = final_type;
                        if (final_type == ColType::BOOL) {
                            columns[c].b_data.resize(total_rows);
                            size_t off = 0;
                            for (unsigned int t = 0; t < num_threads; ++t) {
                                auto& src = thread_cols[t][c].b_data;
                                if (!src.empty()) {
                                    std::memcpy(columns[c].b_data.data() + off, src.data(), src.size());
                                    off += src.size();
                                }
                            }
                        } else if (final_type == ColType::INT64) {
                            columns[c].i_data.resize(total_rows);
                            size_t off = 0;
                            for (unsigned int t = 0; t < num_threads; ++t) {
                                auto& src = thread_cols[t][c].i_data;
                                if (!src.empty()) {
                                    std::memcpy(columns[c].i_data.data() + off, src.data(), src.size() * sizeof(int64_t));
                                    off += src.size();
                                }
                            }
                        } else if (final_type == ColType::FLOAT64) {
                            columns[c].d_data.resize(total_rows);
                            size_t off = 0;
                            for (unsigned int t = 0; t < num_threads; ++t) {
                                auto& src = thread_cols[t][c].d_data;
                                if (!src.empty()) {
                                    std::memcpy(columns[c].d_data.data() + off, src.data(), src.size() * sizeof(double));
                                    off += src.size();
                                }
                            }
                        } else if (all_cat) {
                            columns[c].is_categorical = true;
                            columns[c].cat_codes.resize(total_rows);
                            size_t off = 0;

                            for (unsigned int t = 0; t < num_threads; ++t) {
                                auto& src = thread_cols[t][c];
                                std::vector<int32_t> remap(src.cat_dict.size());
                                for (size_t k = 0; k < src.cat_dict.size(); ++k) {
                                    std::string_view sv(src.cat_dict[k]);
                                    auto it = columns[c].cat_map.find(sv);
                                    if (it != columns[c].cat_map.end()) {
                                        remap[k] = it->second;
                                    } else {
                                        int32_t id = static_cast<int32_t>(columns[c].cat_dict.size());
                                        const std::string& stored = columns[c].cat_dict.emplace_back(sv);
                                        columns[c].cat_map.emplace(std::string_view(stored), id);
                                        remap[k] = id;
                                    }
                                }
                                int32_t* dst = columns[c].cat_codes.data() + off;
                                for (size_t r = 0; r < src.cat_codes.size(); ++r) {
                                    int32_t code = src.cat_codes[r];
                                    dst[r] = (code < 0) ? -1 : remap[static_cast<size_t>(code)];
                                }
                                off += src.cat_codes.size();
                            }
                        } else {
                            columns[c].is_categorical = false;
                            columns[c].s_data.reserve(total_rows);
                            for (unsigned int t = 0; t < num_threads; ++t) {
                                auto& src = thread_cols[t][c].s_data;
                                columns[c].s_data.insert(
                                    columns[c].s_data.end(),
                                    std::make_move_iterator(src.begin()),
                                    std::make_move_iterator(src.end())
                                );
                            }
                        }
                    }
                }
            }
        }
    } // GIL re-acquired safely

    // Zero-Copy Handoff to Python
    py::dict result;
    for (auto& col : columns) {
        if (col.type == ColType::BOOL) {
            result[py::str(col.name)] = vector_to_numpy(std::move(col.b_data)).attr("view")("bool");
        } else if (col.type == ColType::INT64) {
            result[py::str(col.name)] = vector_to_numpy(std::move(col.i_data));
        } else if (col.type == ColType::FLOAT64) {
            result[py::str(col.name)] = vector_to_numpy(std::move(col.d_data));
        } else if (col.is_categorical) {
            py::list cats(col.cat_dict.size());
            for (size_t i = 0; i < col.cat_dict.size(); ++i) {
                cats[i] = py::str(col.cat_dict[i]);
            }
            result[py::str(col.name)] = py::make_tuple(
                py::str("__cat__"),
                vector_to_numpy(std::move(col.cat_codes)),
                std::move(cats)
            );
        } else {
            py::list lst(col.s_data.size());
            for (size_t i = 0; i < col.s_data.size(); ++i) {
                lst[i] = py::str(col.s_data[i]);
            }
            result[py::str(col.name)] = std::move(lst);
        }
    }
    return result;
}

PYBIND11_MODULE(fastparser, m) {
    m.doc() = "High-performance multithreaded dynamic C++ CSV parser";
    m.def("read_csv", &read_csv,
          py::arg("filepath"),
          py::arg("delimiter") = ',',
          py::arg("sample_rows") = 1000,
          py::arg("n_threads") = 0,
          "Parse any CSV file into zero-copy NumPy arrays and categoricals");
}