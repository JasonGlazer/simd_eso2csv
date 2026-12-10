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
// Usage: simd_eso2csv in.eso out.csv [--threads N] [--scalar] [--no-write] [--input=read|map]

#define NOMINMAX
#include <windows.h>

#include <immintrin.h>

#include <algorithm>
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

// The Date/Time column text for a row, built without heap allocation (one per timestamp line).
struct Stamp
{
    char s[48];
    uint32_t n = 0;
    bool operator==(const Stamp &o) const { return n == o.n && memcmp(s, o.s, n) == 0; }
    bool operator!=(const Stamp &o) const { return !(*this == o); }
    void put(const char *p, size_t k)
    {
        k = std::min(k, sizeof s - n);
        memcpy(s + n, p, k);
        n += (uint32_t)k;
    }
    void put2(int v) // two-digit zero-padded (wider if needed, like %02d)
    {
        char b[16];
        int k = snprintf(b, sizeof b, "%02d", v);
        put(b, (size_t)k);
    }
};

// Formats the Date/Time column from a timestamp line (without its trailing newline).
// id 2: 2,dayOfSim,month,day,dst,hour,startMin,endMin,dayType  -> " MM/DD  HH:MM:SS"
// id 3: 3,cumDay,month,day,dst,dayType                         -> " MM/DD"
// id 4: 4,cumDays,month                                         -> "January"
// id 5: 5,cumDays                                               -> "simdays=N"
// id 6: 6,year                                                  -> "YYYY"
static void formatStamp(int id, const char *p, const char *e, Stamp &st)
{
    std::string_view f[10];
    int nf = 0;
    const char *s = p;
    for (const char *q = p;; ++q) {
        if (q == e || *q == ',') {
            if (nf < 10) f[nf++] = std::string_view(s, (size_t)(q - s));
            if (q == e) break;
            s = q + 1;
        }
    }
    st.n = 0;
    if (id == 2 && nf >= 8) {
        int month = toInt(f[2]), day = toInt(f[3]), hour = toInt(f[5]);
        // endMin like "10.00" or "7.50": parse without atof (no allocation, no locale)
        std::string_view em = trim(f[7]);
        double endMin = 0, scale = 1;
        bool frac = false;
        for (char c : em) {
            if (c == '.') frac = true;
            else if (isDigit(c)) {
                if (frac) endMin += (c - '0') * (scale /= 10);
                else endMin = endMin * 10 + (c - '0');
            }
        }
        int hh, mm, ss;
        if (endMin >= 60.0 - 1e-9) {
            hh = hour, mm = 0, ss = 0;
        } else {
            hh = hour - 1;
            int tot = (int)(endMin * 60.0 + 0.5);
            mm = tot / 60, ss = tot % 60;
        }
        st.put(" ", 1), st.put2(month), st.put("/", 1), st.put2(day), st.put("  ", 2);
        st.put2(hh), st.put(":", 1), st.put2(mm), st.put(":", 1), st.put2(ss);
    } else if (id == 3 && nf >= 4) {
        st.put(" ", 1), st.put2(toInt(f[2])), st.put("/", 1), st.put2(toInt(f[3]));
    } else if (id == 4 && nf >= 3) {
        int m = toInt(f[2]);
        if (m >= 1 && m <= 12) st.put(kMonths[m - 1], strlen(kMonths[m - 1]));
    } else if (id == 5 && nf >= 2) {
        std::string_view v = trim(f[1]);
        st.put("simdays=", 8), st.put(v.data(), v.size());
    } else if (id == 6 && nf >= 2) {
        std::string_view v = trim(f[1]);
        st.put(v.data(), v.size());
    }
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
    Stamp prevKey, key;
    bool havePrev = false;
    while (p < end) {
        size_t e = lineAfter(buf, p, end);
        if (e - p >= 2 && buf[p + 1] == ',') {
            if (buf[p] == '1') return p;
            if (buf[p] == '0' + rowId) {
                formatStamp(rowId, buf + p, buf + e - 1, key);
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

// Growable output buffer. Unlike std::string::resize it never zero-fills, and buffers are recycled
// between chunks so their pages stay mapped and warm in cache.
struct OutBuf
{
    char *data = nullptr;
    size_t size = 0, cap = 0;
    ~OutBuf() { free(data); }
    inline char *reserveTail(size_t n) // returns write pointer with at least n bytes free
    {
        if (size + n > cap) {
            size_t nc = std::max(cap * 2, size + n + ((size_t)1 << 20));
            char *nd = (char *)malloc(nc);
            if (size) memcpy(nd, data, size);
            free(data);
            data = nd, cap = nc;
        }
        return data + size;
    }
};

static constexpr size_t kCopy = 32; // fixed-size over-copy width for values

struct RowBuilder
{
    std::vector<Slot> slots;
    std::vector<int32_t> touched; // columns set in this row, normally already in increasing order
    int32_t maxCol = -1;
    bool sorted = true;
    uint32_t valueBytes = 0;
    Stamp stamp;
    bool open = false;
    OutBuf *out;
    const char *srcEnd; // end of the mapped input: over-copying must not read past it

    RowBuilder(size_t ncols, OutBuf *o, const char *srcEnd_) : slots(ncols, Slot{nullptr, 0}), out(o), srcEnd(srcEnd_)
    {
        touched.reserve(ncols);
    }

    inline void set(int32_t col, const char *p, uint32_t n)
    {
        if (!slots[col].p) {
            touched.push_back(col);
            if (col < maxCol) sorted = false;
            else maxCol = col;
        } else {
            valueBytes -= slots[col].n;
        }
        slots[col] = Slot{p, n};
        valueBytes += n;
    }
    void flush()
    {
        if (!open) return;
        open = false;
        if (touched.empty()) return; // ReadVarsESO omits rows with no values
        if (!sorted) std::sort(touched.begin(), touched.end()); // rows where daily/monthly values merged in
        // stamp + one comma per column + values + " \r\n" + over-copy slack
        size_t need = stamp.n + (size_t)(maxCol + 1) + valueBytes + 3 + kCopy;
        char *w = out->reserveTail(need);
        char *const w0 = w;
        memcpy(w, stamp.s, stamp.n);
        w += stamp.n;
        int32_t prev = -1;
        for (int32_t c : touched) {
            int32_t gap = c - prev; // one comma before each column prev+1..c
            if (gap == 1) *w++ = ',';
            else {
                memset(w, ',', (size_t)gap);
                w += gap;
            }
            const Slot &s = slots[c];
            if (s.n <= kCopy && s.p + kCopy <= srcEnd) {
                _mm256_storeu_si256((__m256i *)w, _mm256_loadu_si256((const __m256i *)s.p));
            } else {
                memcpy(w, s.p, s.n);
            }
            w += s.n;
            slots[c].p = nullptr;
            prev = c;
        }
        *w++ = ' '; // ReadVarsESO ends each line with " \r\n"
        *w++ = '\r';
        *w++ = '\n';
        out->size += (size_t)(w - w0);
        touched.clear();
        maxCol = -1;
        sorted = true;
        valueBytes = 0;
    }
    void startRow(const Stamp &s)
    {
        flush();
        stamp = s;
        open = true;
    }
};

template <class Scanner>
static void convertChunk(const char *buf, size_t end, const char *srcEnd, const Dictionary &dict, OutBuf &out)
{
    // buf[0, end) is one chunk starting at a row boundary; srcEnd bounds how far values may be over-read
    RowBuilder row(dict.names.size(), &out, srcEnd);
    Stamp st;
    const int32_t *colOf = dict.colOfId.data();
    const size_t nIds = dict.colOfId.size();
    Scanner sc(buf, 0, end);
    size_t p = 0;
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
            const char *le = buf + (e > p ? e - 1 : p);
            if (id == 1) {
                row.flush();
            } else if ((int)id == dict.rowId) {
                // a stamp repeating the open row's time (e.g. hourly stamp after the last timestep) merges into it
                formatStamp((int)id, buf + p, le, st);
                if (!row.open || st != row.stamp) row.startRow(st);
            } else if (!row.open && (int)id > dict.rowId) {
                formatStamp((int)id, buf + p, le, st);
                row.startRow(st);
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

// ---------------------------------------------------------------- conversion drivers
// Each worker reads its chunk with ReadFile into a reused buffer. For a file in the OS cache this is
// cheaper than page-faulting a memory-mapped view (~0.07 s vs ~0.12 s per 526 MB on one thread), and
// the buffer stays warm in cache. The memory map is still used for the dictionary and chunk splitting.
struct Reader
{
    HANDLE h = INVALID_HANDLE_VALUE;
    char *data = nullptr; // chunk bytes
    const char *srcEnd = nullptr; // values may be over-read up to here
    size_t cap = 0;
    const char *mapped = nullptr; // if set, use the memory map instead of ReadFile
    size_t mappedSize = 0;
    char *own = nullptr;
    Reader(const char *path, const char *map, size_t mapSize) : mapped(map), mappedSize(mapSize)
    {
        if (!mapped) h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    }
    ~Reader()
    {
        free(own);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    // makes [off, off+len) available at data, with srcEnd >= data + len (+ kCopy when reading)
    bool read(size_t off, size_t len)
    {
        if (mapped) {
            data = const_cast<char *>(mapped + off);
            srcEnd = mapped + mappedSize;
            return true;
        }
        data = own;
        if (len + kCopy > cap) {
            free(own);
            cap = len + kCopy + (len >> 2);
            data = own = (char *)malloc(cap);
        }
        srcEnd = data + len + kCopy;
        size_t got = 0;
        while (got < len) {
            OVERLAPPED ov{};
            uint64_t o = off + got;
            ov.Offset = (DWORD)o;
            ov.OffsetHigh = (DWORD)(o >> 32);
            DWORD r = 0, k = (DWORD)std::min<size_t>(len - got, (size_t)1 << 30);
            if (!ReadFile(h, data + got, k, &r, &ov) || r == 0) return false;
            got += r;
        }
        return true;
    }
};

struct Job
{
    const char *path;
    const char *map; // non-null: read chunks from the memory map
    size_t mapSize;
    const Dictionary *dict;
    const std::vector<size_t> *bounds;
    bool scalar;
    size_t chunks() const { return bounds->size() - 1; }
    void run(size_t i, OutBuf &b, Reader &rd) const
    {
        b.size = 0;
        size_t off = (*bounds)[i], len = (*bounds)[i + 1] - off;
        if (!rd.read(off, len)) {
            fprintf(stderr, "read failed\n");
            exit(1);
        }
        if (scalar) convertChunk<ScalarScanner>(rd.data, len, rd.srcEnd, *dict, b);
        else convertChunk<SimdScanner>(rd.data, len, rd.srcEnd, *dict, b);
    }
};

static OutBuf *takeBuf(std::vector<OutBuf *> &freeBufs)
{
    if (freeBufs.empty()) return new OutBuf;
    OutBuf *b = freeBufs.back();
    freeBufs.pop_back();
    return b;
}

static void writeAll(HANDLE fo, const char *p, size_t n)
{
    while (n) {
        DWORD w = 0, k = (DWORD)std::min<size_t>(n, (size_t)1 << 30);
        if (!WriteFile(fo, p, k, &w, nullptr) || w == 0) {
            fprintf(stderr, "write failed\n");
            exit(1);
        }
        p += w, n -= w;
    }
}

// Ordered writer: workers parse chunks ahead, the calling thread WriteFile()s them in order.
// With one thread the same buffer is reused for every chunk. fo may be INVALID_HANDLE_VALUE (timing only).
static uint64_t runOrdered(const Job &job, unsigned nThreads, HANDLE fo)
{
    const size_t n = job.chunks();
    uint64_t bytes = 0;
    auto emit = [&](OutBuf *b) {
        bytes += b->size;
        if (fo != INVALID_HANDLE_VALUE) writeAll(fo, b->data, b->size);
    };
    if (nThreads == 1) {
        OutBuf b;
        Reader rd(job.path, job.map, job.mapSize);
        for (size_t i = 0; i < n; ++i) {
            job.run(i, b, rd);
            emit(&b);
        }
        return bytes;
    }
    std::vector<OutBuf *> outs(n, nullptr), freeBufs;
    std::vector<char> done(n, 0);
    std::mutex mtx;
    std::condition_variable cvDone, cvAhead;
    std::atomic<size_t> nextChunk{0};
    size_t written = 0;                           // guarded by mtx
    const size_t maxAhead = (size_t)nThreads + 2; // bounds buffers in flight: fewer fresh pages, warmer cache
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < nThreads; ++t)
        pool.emplace_back([&] {
            Reader rd(job.path, job.map, job.mapSize); // own handle per thread so positional reads don't serialize
            for (;;) {
                size_t i = nextChunk++;
                if (i >= n) return;
                OutBuf *b;
                {
                    std::unique_lock<std::mutex> lk(mtx);
                    cvAhead.wait(lk, [&] { return i < written + maxAhead; });
                    b = takeBuf(freeBufs);
                }
                job.run(i, *b, rd);
                {
                    std::lock_guard<std::mutex> lk(mtx);
                    outs[i] = b;
                    done[i] = 1;
                }
                cvDone.notify_one();
            }
        });
    for (size_t i = 0; i < n; ++i) {
        OutBuf *b;
        {
            std::unique_lock<std::mutex> lk(mtx);
            cvDone.wait(lk, [&] { return done[i] != 0; });
            b = outs[i];
        }
        emit(b);
        {
            std::lock_guard<std::mutex> lk(mtx);
            freeBufs.push_back(b);
            written = i + 1;
        }
        cvAhead.notify_all();
    }
    for (auto &th : pool) th.join();
    for (OutBuf *b : freeBufs) delete b;
    return bytes;
}

// ---------------------------------------------------------------- main
int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: simd_eso2csv in.eso out.csv [--threads N] [--scalar] [--no-write] [--input=read|map]\n");
        return 2;
    }
    const char *inPath = argv[1], *outPath = argv[2];
    // Default 4 threads: one thread parses ~0.8 GB/s of ESO while the single in-order writer pushes ~2 GB/s
    // of CSV into the OS file cache, so ~3-4 parsers keep the writer saturated; more only contend with it.
    unsigned nThreads = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
    bool scalar = false, noWrite = false;
    int input = -1; // -1 auto, 0 ReadFile, 1 memory map
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) nThreads = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--scalar")) scalar = true;
        else if (!strcmp(argv[i], "--no-write")) noWrite = true;
        else if (!strcmp(argv[i], "--input=read")) input = 0;
        else if (!strcmp(argv[i], "--input=map")) input = 1;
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

    // chunk boundaries: ~2 MB chunks (at least 8 per thread), small enough that each chunk's output
    // buffer stays in cache and is recycled, large enough that per-chunk overhead is negligible
    size_t body = dict.bodyStart, bodyLen = size - body;
    size_t nChunks = std::max<size_t>((size_t)nThreads * 8, bodyLen / ((size_t)2 << 20));
    if (bodyLen < ((size_t)1 << 20)) nChunks = 1;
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

    // Chunk input: ReadFile into a reused per-thread buffer is cheaper than faulting in mapped pages, but
    // with many threads the parallel kernel copies contend; there the shared memory map is faster.
    bool mapInput = input == 1 || (input == -1 && nThreads > 4);
    Job job{inPath, mapInput ? buf : nullptr, size, &dict, &bounds, scalar};
    uint64_t bytesOut = 0;
    if (noWrite) {
        bytesOut = runOrdered(job, nThreads, INVALID_HANDLE_VALUE);
    } else {
        HANDLE fo = CreateFileA(outPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fo == INVALID_HANDLE_VALUE) {
            fprintf(stderr, "cannot write %s\n", outPath);
            return 1;
        }
        std::string hdr = "Date/Time";
        for (auto &nm : dict.names) hdr += ',' + nm;
        hdr += " \r\n";
        writeAll(fo, hdr.data(), hdr.size());
        bytesOut = runOrdered(job, nThreads, fo);
        CloseHandle(fo);
    }
    auto t3 = Clock::now();

    fprintf(stderr,
            "simd_eso2csv: %s, %s, %u thread(s), %zu chunk(s), %zu columns\n"
            "  input %.1f MB, output %.1f MB\n"
            "  dictionary %.3fs, split %.3fs, convert+write %.3fs, total %.3fs  (%.0f MB/s)\n",
            scalar ? "scalar" : "avx2", noWrite ? "no write" : "written", nThreads, nChunks, dict.names.size(), size / 1e6, bytesOut / 1e6, secs(t0, t1),
            secs(t1, t2), secs(t2, t3), secs(t0, t3), size / 1e6 / secs(t0, t3));
    return 0;
}
