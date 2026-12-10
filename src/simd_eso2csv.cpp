// simd_eso2csv - prototype fast ESO -> CSV converter (ReadVarsESO-compatible output, "unlimited" columns)
//
// Approach:
//   * memory-map the .eso
//   * parse the data dictionary serially (small)
//   * split the body into chunks at "safe" timestamp lines (a new report-time row starts there)
//   * each chunk is scanned for structural characters (',' and '\n') 64 bytes at a time with AVX2,
//     simdjson "stage 1" style; values are never converted to double, the bytes are copied
//   * long (one value per line) -> wide (one row per timestamp) pivot per chunk
//   * chunks are processed by a thread pool and written to the output in order
//
// Usage: simd_eso2csv in.eso out.csv [--threads N] [--scalar] [--no-write]

#define NOMINMAX
#include <windows.h>

#include <immintrin.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;
static double secs(Clock::time_point a, Clock::time_point b)
{
    return std::chrono::duration<double>(b - a).count();
}

// ---------------------------------------------------------------- memory map
struct MappedFile
{
    const char *data = nullptr;
    size_t size = 0;
    HANDLE hFile = INVALID_HANDLE_VALUE, hMap = nullptr;
    bool open(const char *path)
    {
        hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz;
        GetFileSizeEx(hFile, &sz);
        size = (size_t)sz.QuadPart;
        hMap = CreateFileMappingA(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!hMap) return false;
        data = (const char *)MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
        return data != nullptr;
    }
    ~MappedFile()
    {
        if (data) UnmapViewOfFile(data);
        if (hMap) CloseHandle(hMap);
        if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
    }
};

// ---------------------------------------------------------------- structural scanners
// Returns successive positions of ',' or '\n' in [pos, end); returns end when exhausted.

// AVX2: classify 64 bytes at a time into a bitmask, then pop bits with tzcnt.
struct SimdScanner
{
    const char *buf;
    size_t end;
    size_t blockPos; // start of current 64-byte block
    uint64_t mask;   // remaining structural bits in current block

    static inline uint64_t classify(const char *p)
    {
        const __m256i nl = _mm256_set1_epi8('\n');
        const __m256i cm = _mm256_set1_epi8(',');
        __m256i a = _mm256_loadu_si256((const __m256i *)p);
        __m256i b = _mm256_loadu_si256((const __m256i *)(p + 32));
        uint32_t ma = (uint32_t)_mm256_movemask_epi8(_mm256_or_si256(_mm256_cmpeq_epi8(a, nl), _mm256_cmpeq_epi8(a, cm)));
        uint32_t mb = (uint32_t)_mm256_movemask_epi8(_mm256_or_si256(_mm256_cmpeq_epi8(b, nl), _mm256_cmpeq_epi8(b, cm)));
        return (uint64_t)ma | ((uint64_t)mb << 32);
    }
    uint64_t classifyTail(size_t p) const
    {
        uint64_t m = 0;
        for (size_t i = p; i < end && i < p + 64; ++i)
            if (buf[i] == '\n' || buf[i] == ',') m |= 1ull << (i - p);
        return m;
    }
    void load()
    {
        mask = (blockPos + 64 <= end) ? classify(buf + blockPos) : classifyTail(blockPos);
    }
    SimdScanner(const char *b, size_t start, size_t e) : buf(b), end(e)
    {
        blockPos = start;
        load();
    }
    // reposition to `p` (used after scalar handling of special lines)
    void seek(size_t p)
    {
        blockPos = p;
        load();
    }
    inline size_t next()
    {
        while (mask == 0) {
            blockPos += 64;
            if (blockPos >= end) return end;
            load();
        }
        size_t r = blockPos + (size_t)_tzcnt_u64(mask);
        mask &= mask - 1;
        return r < end ? r : end;
    }
};

// Scalar byte-at-a-time baseline, for measuring what the SIMD scan buys.
struct ScalarScanner
{
    const char *buf;
    size_t end, pos;
    ScalarScanner(const char *b, size_t start, size_t e) : buf(b), end(e), pos(start) {}
    void seek(size_t p) { pos = p; }
    inline size_t next()
    {
        while (pos < end) {
            char c = buf[pos++];
            if (c == ',' || c == '\n') return pos - 1;
        }
        return end;
    }
};

// ---------------------------------------------------------------- helpers
static inline bool isDigit(char c) { return c >= '0' && c <= '9'; }

static inline std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\r' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

static void splitFields(std::string_view line, std::vector<std::string_view> &out)
{
    out.clear();
    size_t s = 0;
    for (size_t i = 0; i <= line.size(); ++i) {
        if (i == line.size() || line[i] == ',') {
            out.push_back(line.substr(s, i - s));
            s = i + 1;
        }
    }
}

static int toInt(std::string_view s)
{
    s = trim(s);
    int v = 0;
    bool neg = false;
    size_t i = 0;
    if (i < s.size() && s[i] == '-') neg = true, ++i;
    for (; i < s.size() && isDigit(s[i]); ++i) v = v * 10 + (s[i] - '0');
    return neg ? -v : v;
}

static const char *kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                "July",    "August",   "September", "October", "November", "December"};

// Formats the Date/Time column from a timestamp line. Returns false if not a row-starting stamp.
// id 2: 2,dayOfSim,month,day,dst,hour,startMin,endMin,dayType  -> " MM/DD  HH:MM:SS"
// id 3: 3,cumDay,month,day,dst,dayType                         -> " MM/DD"
// id 4: 4,cumDays,month                                         -> "January"
// id 5: 5,cumDays                                               -> "simdays=N"
// id 6: 6,year                                                  -> "YYYY"
static std::string formatStamp(int id, std::string_view line)
{
    std::vector<std::string_view> f;
    splitFields(line, f);
    char b[64];
    if (id == 2 && f.size() >= 8) {
        int month = toInt(f[2]), day = toInt(f[3]), hour = toInt(f[5]);
        double endMin = atof(std::string(trim(f[7])).c_str());
        int hh, mm, ss;
        if (endMin >= 60.0 - 1e-9) {
            hh = hour, mm = 0, ss = 0;
        } else {
            hh = hour - 1;
            int tot = (int)(endMin * 60.0 + 0.5);
            mm = tot / 60, ss = tot % 60;
        }
        snprintf(b, sizeof b, " %02d/%02d  %02d:%02d:%02d", month, day, hh, mm, ss);
        return b;
    }
    if (id == 3 && f.size() >= 4) {
        snprintf(b, sizeof b, " %02d/%02d", toInt(f[2]), toInt(f[3]));
        return b;
    }
    if (id == 4 && f.size() >= 3) {
        int m = toInt(f[2]);
        return (m >= 1 && m <= 12) ? kMonths[m - 1] : "";
    }
    if (id == 5 && f.size() >= 2) return "simdays=" + std::string(trim(f[1]));
    if (id == 6 && f.size() >= 2) return std::string(trim(f[1]));
    return "";
}

// ---------------------------------------------------------------- dictionary
struct Dictionary
{
    std::vector<int32_t> colOfId; // id -> column (0-based), -1 if none
    std::vector<std::string> names;
    size_t bodyStart = 0; // first byte after "End of Data Dictionary\n"
    int rowId = 6;        // timestamp id that starts rows: the most frequent reporting interval present (2..6)
};

static int stampIdForFreq(std::string_view f)
{
    if (f == "Daily") return 3;
    if (f == "Monthly") return 4;
    if (f == "RunPeriod") return 5;
    if (f == "Annual") return 6;
    return 2; // TimeStep, Hourly, Each Call, Detailed
}

static bool parseDictionary(const char *buf, size_t size, Dictionary &d)
{
    size_t p = 0;
    std::vector<std::string_view> f;
    while (p < size) {
        const char *nl = (const char *)memchr(buf + p, '\n', size - p);
        size_t e = nl ? (size_t)(nl - buf) : size;
        std::string_view line = trim(std::string_view(buf + p, e - p));
        p = e + 1;
        if (line.substr(0, 22) == "End of Data Dictionary") {
            d.bodyStart = p;
            return true;
        }
        if (line.empty() || !isDigit(line[0])) continue;
        size_t c1 = line.find(',');
        if (c1 == std::string_view::npos) continue;
        int id = toInt(line.substr(0, c1));
        if (id <= 6) continue; // timestamp/environment definitions
        size_t c2 = line.find(',', c1 + 1);
        if (c2 == std::string_view::npos) continue;
        std::string_view rest = line.substr(c2 + 1);
        std::string_view freq;
        size_t bang = rest.find('!');
        if (bang != std::string_view::npos) {
            freq = rest.substr(bang + 1);
            rest = rest.substr(0, bang);
            size_t br = freq.find(" [");
            if (br != std::string_view::npos) freq = freq.substr(0, br);
            freq = trim(freq);
        }
        rest = trim(rest);
        d.rowId = std::min(d.rowId, stampIdForFreq(freq));
        std::string name(rest);
        size_t c = name.find(',');
        if (c != std::string::npos) name[c] = ':'; // Key,Variable -> Key:Variable
        name += "(";
        name += freq;
        name += ")";
        if ((size_t)id >= d.colOfId.size()) d.colOfId.resize(id + 1, -1);
        d.colOfId[id] = (int32_t)d.names.size();
        d.names.push_back(std::move(name));
    }
    return false;
}

// ---------------------------------------------------------------- chunking
// A chunk must start at a line where ReadVarsESO starts a new row: an environment line (id 1), or a
// row-starting stamp line (id rowId) whose time differs from the previous one (an hourly stamp that
// repeats the last timestep's time merges into that row, so it is not a safe split point).
static size_t lineAfter(const char *buf, size_t p, size_t end)
{
    const char *nl = (const char *)memchr(buf + p, '\n', end - p);
    return nl ? (size_t)(nl - buf) + 1 : end;
}

static size_t findSafeSplit(const char *buf, size_t from, size_t end, int rowId)
{
    size_t p = lineAfter(buf, from, end); // move to a line start
    std::string prevKey;
    bool havePrev = false;
    while (p < end) {
        size_t e = lineAfter(buf, p, end);
        if (e - p >= 2 && buf[p + 1] == ',') {
            if (buf[p] == '1') return p;
            if (buf[p] == '0' + rowId) {
                std::string key = formatStamp(rowId, std::string_view(buf + p, e - p - 1));
                if (havePrev && key != prevKey) return p;
                prevKey = key;
                havePrev = true;
            }
        }
        p = e;
    }
    return end;
}

// ---------------------------------------------------------------- per-chunk conversion
struct Slot
{
    const char *p;
    uint32_t n;
};

struct RowBuilder
{
    std::vector<Slot> slots;
    std::vector<int32_t> touched;
    int32_t maxCol = -1;
    std::string stamp;
    bool open = false;
    std::string *out;

    explicit RowBuilder(size_t ncols, std::string *o) : slots(ncols, Slot{nullptr, 0}), out(o) {}

    inline void set(int32_t col, const char *p, uint32_t n)
    {
        if (!slots[col].p) touched.push_back(col);
        slots[col] = Slot{p, n};
        if (col > maxCol) maxCol = col;
    }
    void flush()
    {
        if (!open) return;
        if (touched.empty()) { // ReadVarsESO omits rows with no values
            open = false;
            return;
        }
        std::string &o = *out;
        o += stamp;
        // pre-size: commas + values
        size_t need = (size_t)(maxCol + 1) + 3;
        for (int32_t c : touched) need += slots[c].n;
        size_t base = o.size();
        o.resize(base + need);
        char *w = &o[base];
        for (int32_t c = 0; c <= maxCol; ++c) {
            *w++ = ',';
            const Slot &s = slots[c];
            if (s.p) {
                memcpy(w, s.p, s.n);
                w += s.n;
            }
        }
        *w++ = ' '; // ReadVarsESO ends each line with " \r\n"
        *w++ = '\r';
        *w++ = '\n';
        o.resize(w - o.data());
        for (int32_t c : touched) slots[c].p = nullptr;
        touched.clear();
        maxCol = -1;
        open = false;
    }
    void startRow(std::string &&s)
    {
        flush();
        stamp = std::move(s);
        open = true;
    }
};

template <class Scanner>
static void convertChunk(const char *buf, size_t begin, size_t end, const Dictionary &dict, std::string &out)
{
    RowBuilder row(dict.names.size(), &out);
    const int32_t *colOf = dict.colOfId.data();
    const size_t nIds = dict.colOfId.size();
    Scanner sc(buf, begin, end);
    size_t p = begin;
    while (p < end) {
        size_t c1 = sc.next(); // end of id field (',' or '\n')
        if (c1 >= end) break;
        // parse id
        uint32_t id = 0;
        size_t q = p;
        while (q < c1 && isDigit(buf[q])) id = id * 10 + (buf[q++] - '0');
        if (q == p) { // not a data line: "End of Data", etc.
            if (std::string_view(buf + p, std::min<size_t>(11, end - p)) == "End of Data") break;
            size_t e = (buf[c1] == '\n') ? c1 : lineAfter(buf, p, end) - 1;
            p = e + 1;
            sc.seek(p);
            continue;
        }
        if (buf[c1] == '\n') { // "0" line or similar
            p = c1 + 1;
            continue;
        }
        if (id <= 6) {
            size_t e = lineAfter(buf, p, end);
            std::string_view line(buf + p, (e > p ? e - 1 : p) - p);
            if (id == 1) {
                row.flush();
            } else if ((int)id == dict.rowId) {
                // a stamp repeating the open row's time (e.g. hourly stamp after the last timestep) merges into it
                std::string s = formatStamp((int)id, line);
                if (!row.open || s != row.stamp) row.startRow(std::move(s));
            } else if (!row.open && (int)id > dict.rowId) {
                row.startRow(formatStamp((int)id, line));
            }
            // lower-frequency stamps (id > rowId) merge their values into the current row
            p = e;
            sc.seek(p);
            continue;
        }
        size_t c2 = sc.next(); // end of first value
        size_t vEnd = c2;
        if (vEnd > c1 + 1 && buf[vEnd - 1] == '\r') --vEnd;
        if (id < nIds) {
            int32_t col = colOf[id];
            if (col >= 0) row.set(col, buf + c1 + 1, (uint32_t)(vEnd - c1 - 1));
        }
        // skip remaining fields (daily/monthly min/max) to end of line
        size_t s = c2;
        while (s < end && buf[s] != '\n') s = sc.next();
        p = s + 1;
    }
    row.flush();
}

// ---------------------------------------------------------------- main
int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: simd_eso2csv in.eso out.csv [--threads N] [--scalar] [--no-write]\n");
        return 2;
    }
    const char *inPath = argv[1], *outPath = argv[2];
    unsigned nThreads = std::thread::hardware_concurrency();
    bool scalar = false, noWrite = false;
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) nThreads = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--scalar")) scalar = true;
        else if (!strcmp(argv[i], "--no-write")) noWrite = true;
    }
    if (nThreads < 1) nThreads = 1;

    auto t0 = Clock::now();
    MappedFile mf;
    if (!mf.open(inPath)) {
        fprintf(stderr, "cannot open %s\n", inPath);
        return 1;
    }
    const char *buf = mf.data;
    size_t size = mf.size;

    Dictionary dict;
    if (!parseDictionary(buf, size, dict)) {
        fprintf(stderr, "no data dictionary end found\n");
        return 1;
    }
    auto t1 = Clock::now();

    // chunk boundaries
    size_t body = dict.bodyStart, bodyLen = size - body;
    size_t nChunks = nThreads == 1 ? 1 : (size_t)nThreads * 8;
    if (bodyLen < (size_t)4 << 20) nChunks = 1;
    std::vector<size_t> bounds{body};
    for (size_t k = 1; k < nChunks; ++k) {
        size_t target = body + bodyLen / nChunks * k;
        if (target <= bounds.back()) continue;
        size_t s = findSafeSplit(buf, target, size, dict.rowId);
        if (s > bounds.back() && s < size) bounds.push_back(s);
    }
    bounds.push_back(size);
    nChunks = bounds.size() - 1;
    auto t2 = Clock::now();

    FILE *fo = nullptr;
    if (!noWrite) {
        fo = fopen(outPath, "wb");
        if (!fo) {
            fprintf(stderr, "cannot write %s\n", outPath);
            return 1;
        }
        setvbuf(fo, nullptr, _IOFBF, 1 << 20);
        std::string hdr = "Date/Time";
        for (auto &n : dict.names) hdr += ',' + n;
        hdr += " \r\n";
        fwrite(hdr.data(), 1, hdr.size(), fo);
    }

    std::vector<std::string> outs(nChunks);
    std::vector<char> done(nChunks, 0);
    std::mutex mtx;
    std::condition_variable cv;
    std::atomic<size_t> nextChunk{0};
    std::atomic<uint64_t> bytesOut{0};

    auto work = [&](size_t i) {
        outs[i].reserve((bounds[i + 1] - bounds[i]) * 9 / 10);
        if (scalar) convertChunk<ScalarScanner>(buf, bounds[i], bounds[i + 1], dict, outs[i]);
        else convertChunk<SimdScanner>(buf, bounds[i], bounds[i + 1], dict, outs[i]);
    };

    double writeSecs = 0;
    auto emit = [&](size_t i) {
        auto a = Clock::now();
        bytesOut += outs[i].size();
        if (fo) fwrite(outs[i].data(), 1, outs[i].size(), fo);
        std::string().swap(outs[i]);
        writeSecs += secs(a, Clock::now());
    };

    if (nThreads == 1) {
        for (size_t i = 0; i < nChunks; ++i) {
            work(i);
            emit(i);
        }
    } else {
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < nThreads; ++t)
            pool.emplace_back([&] {
                for (;;) {
                    size_t i = nextChunk++;
                    if (i >= nChunks) return;
                    work(i);
                    {
                        std::lock_guard<std::mutex> lk(mtx);
                        done[i] = 1;
                    }
                    cv.notify_all();
                }
            });
        // main thread writes chunks in order as they complete (overlaps I/O with parsing)
        for (size_t i = 0; i < nChunks; ++i) {
            std::unique_lock<std::mutex> lk(mtx);
            cv.wait(lk, [&] { return done[i] != 0; });
            lk.unlock();
            emit(i);
        }
        for (auto &th : pool) th.join();
    }
    if (fo) fclose(fo);
    auto t3 = Clock::now();

    fprintf(stderr,
            "simd_eso2csv: %s, %u thread(s), %zu chunk(s), %zu columns\n"
            "  input %.1f MB, output %.1f MB\n"
            "  dictionary %.3fs, split %.3fs, convert+write %.3fs (writer busy %.3fs), total %.3fs  (%.0f MB/s)\n",
            scalar ? "scalar" : "avx2", nThreads, nChunks, dict.names.size(), size / 1e6, bytesOut.load() / 1e6, secs(t0, t1),
            secs(t1, t2), secs(t2, t3), writeSecs, secs(t0, t3), size / 1e6 / secs(t0, t3));
    return 0;
}
