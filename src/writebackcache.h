#pragma once
// Write-back cache of BackendRaid for RAID 0 and RAID 1 (RAID 5 has its own row
// cache). write() copies the data and returns; worker threads write it out,
// joining writes that continue each other.
//
// Which write goes next:
//  - the oldest waiting one; every other time the oldest one somebody (a read,
//    or an overlapping write) is waiting for, if there is any;
//  - kFew runs may be written at once. More only for small writes that do not
//    continue a run being written (random I/O): a sequential stream stays at a
//    few runs, so its pieces queue up and are joined;
//  - a worker never passes over the chosen write: if it may not start yet,
//    the worker waits for a run to finish. So nothing can starve.
//
// Rules:
//  - unfinished entries never overlap: a write waits for the ones it overlaps
//    (or is copied into a not yet started one that contains it), so the disks
//    see overlapping writes in the order they were accepted;
//  - new entries are admitted in the order the writers arrived, so a large write
//    gets its room too;
//  - waitRange() (before a read) returns when everything overlapping that was
//    accepted before the call is written (later writes are not waited for);
//  - drain() returns when everything accepted before the call is written;
//  - a failed background write is never forgotten: from then on write() and
//    drain() fail, and reads of the lost range fail (all reads, if the range
//    could not even be recorded). A writer that throws has failed.

#include <QMutex>
#include <QWaitCondition>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <new>
#include <thread>
#include <utility>
#include <vector>

class WriteBackCache
{
public:
    // Writes one run to the array; false on failure. Called from the workers.
    using Writer = std::function<bool(uint64_t offset, const uint8_t *data, uint32_t length)>;

    WriteBackCache(Writer writer, int threads, size_t budgetBytes, uint32_t maxRun)
        : m_writer(std::move(writer)), m_budget(budgetBytes), m_maxRun(maxRun)
    {
        m_activeEnds.reserve(threads);
        for (int i = 0; i < threads; ++i)
            m_threads.emplace_back(&WriteBackCache::run, this);
    }

    // Writes out what is left. No other call may be in progress.
    ~WriteBackCache()
    {
        {
            QMutexLocker l(&m_mutex);
            m_stopping = true;
            m_work.wakeAll();
        }
        for (auto &t : m_threads)
            t.join();
    }

    bool write(uint64_t offset, const uint8_t *data, uint32_t length)
    {
        const uint64_t end = offset + length;
        QMutexLocker l(&m_mutex);
        for (;;) {
            // First wait out overlapping entries, outside the admission order:
            // this must not hold up writes elsewhere.
            for (;;) {
                if (m_failed)
                    return false;
                const auto at = firstEndingAfter(offset);
                if (at == m_index.end() || at->first >= end)
                    break;
                // Rewrite of data still waiting (file system metadata does
                // this all the time): update it in place.
                Entry &e = *at->second;
                if (!e.writing && e.offset <= offset && end <= e.end()) {
                    memcpy(e.data.data() + (offset - e.offset), data, length);
                    return true;
                }
                want(offset, end);
                m_done.wait(&m_mutex);
            }

            // Then wait for room, in arrival order.
            const uint64_t ticket = m_nextTicket++;
            bool overlapped = false;
            for (;;) {
                if (ticket == m_serving) {
                    if (m_failed)
                        break;
                    const auto at = firstEndingAfter(offset);
                    overlapped = at != m_index.end() && at->first < end;
                    if (overlapped || m_entries.empty()
                        || (m_entries.size() < kMaxEntries && m_bytes + length <= m_budget))
                        break;
                }
                m_done.wait(&m_mutex);
            }
            const bool ok = !overlapped && !m_failed && add(offset, data, length);
            ++m_serving;
            m_done.wakeAll();   // the next writer's turn
            if (!overlapped)
                return ok;
            // An overlapping write got in meanwhile: start over.
        }
    }

    bool waitRange(uint64_t offset, uint32_t length)
    {
        const uint64_t end = offset + length;
        QMutexLocker l(&m_mutex);
        const uint64_t upTo = m_nextSeq;   // later writes are not waited for
        want(offset, end);
        for (;;) {
            bool busy = false;
            for (auto at = firstEndingAfter(offset); at != m_index.end() && at->first < end; ++at)
                if (at->second->seq < upTo) { busy = true; break; }
            if (!busy)
                break;
            m_done.wait(&m_mutex);
        }
        if (m_lostUnknown)
            return false;
        for (const auto &r : m_lost)
            if (r.first < end && offset < r.second)
                return false;
        return true;
    }

    bool drain()
    {
        QMutexLocker l(&m_mutex);
        const uint64_t upTo = m_nextSeq;   // later writes are not waited for
        // Entries are appended in sequence order: the front one is the oldest.
        while (!m_entries.empty() && m_entries.front().seq < upTo)
            m_done.wait(&m_mutex);
        return !m_failed;
    }

private:
    struct Entry;
    using EntryIt = std::list<Entry>::iterator;
    using Index   = std::map<uint64_t, EntryIt>;      // by offset
    struct Entry {
        uint64_t seq;
        uint64_t offset;
        std::vector<uint8_t> data;
        bool writing;
        bool wanted;           // somebody waits for it
        Index::iterator pos;   // in m_index
        Entry *next;           // next entry of the same run, once writing
        uint64_t end() const { return offset + data.size(); }
    };
    // Bounds the searches; small writes are limited by this or by the budget.
    static constexpr size_t   kMaxEntries = 4096;
    static constexpr uint32_t kSmall      = 64u << 10;
    static constexpr size_t   kFew        = 4;

    // First unfinished entry (by offset) that ends after `offset`. Entries
    // never overlap, so it is the one containing `offset` or the next one.
    Index::iterator firstEndingAfter(uint64_t offset)
    {
        auto at = m_index.upper_bound(offset);
        if (at != m_index.begin() && std::prev(at)->second->end() > offset)
            --at;
        return at;
    }

    void want(uint64_t offset, uint64_t end)
    {
        for (auto at = firstEndingAfter(offset); at != m_index.end() && at->first < end; ++at) {
            Entry &e = *at->second;
            if (!e.writing && !e.wanted) {
                e.wanted = true;
                ++m_wanted;
            }
        }
    }

    bool add(uint64_t offset, const uint8_t *data, uint32_t length)
    {
        try {
            m_entries.push_back({m_nextSeq, offset, std::vector<uint8_t>(data, data + length),
                                 false, false, {}, nullptr});
        } catch (const std::bad_alloc &) {
            return false;
        }
        const EntryIt added = std::prev(m_entries.end());
        try {
            added->pos = m_index.emplace(offset, added).first;
        } catch (const std::bad_alloc &) {
            m_entries.pop_back();
            return false;
        }
        ++m_nextSeq;
        ++m_waiting;
        m_bytes += length;
        m_work.wakeOne();
        return true;
    }

    // The write to start next, or null if there is none or it has to wait.
    Entry *choose()
    {
        if (m_waiting == 0)
            return nullptr;
        const bool forWaiter = m_waiterTurn && m_wanted > 0;
        for (Entry &e : m_entries) {
            if (e.writing || (forWaiter && !e.wanted))
                continue;
            if (m_activeEnds.size() < kFew)
                return &e;
            if (e.data.size() >= kSmall)
                return nullptr;
            for (uint64_t end : m_activeEnds)
                if (end == e.offset)
                    return nullptr;
            return &e;
        }
        return nullptr;
    }

    // Marks `first` and the waiting entries continuing it as being written.
    uint32_t take(Entry &first)
    {
        uint32_t total = 0;
        uint64_t end = first.offset;
        Entry *prev = nullptr;
        for (auto at = first.pos; at != m_index.end(); ++at) {
            Entry &e = *at->second;
            if (prev && (e.writing || e.offset != end || total + e.data.size() > m_maxRun))
                break;
            e.writing = true;
            e.next = nullptr;
            --m_waiting;
            if (e.wanted)
                --m_wanted;
            if (prev)
                prev->next = &e;
            prev = &e;
            total += (uint32_t)e.data.size();
            end = e.end();
        }
        m_activeEnds.push_back(end);   // reserved: cannot throw
        m_waiterTurn = !m_waiterTurn;
        return total;
    }

    // Nothing may be thrown out of a worker thread.
    bool callWriter(uint64_t offset, const uint8_t *data, uint32_t length) noexcept
    {
        try {
            return m_writer(offset, data, length);
        } catch (...) {
            return false;
        }
    }

    void run()
    {
        std::vector<uint8_t> joined;
        QMutexLocker l(&m_mutex);
        for (;;) {
            Entry *first = choose();
            if (!first) {
                if (m_stopping && m_waiting == 0)
                    return;
                m_work.wait(&m_mutex);
                continue;
            }
            const uint64_t offset = first->offset;
            const uint32_t total = take(*first);
            if (m_stopping)
                m_work.wakeAll();
            else if (m_waiting > 0)
                m_work.wakeOne();   // there may be work for another one

            l.unlock();
            bool ok = true;
            bool join = first->next != nullptr;
            if (join) {
                try {
                    joined.resize(total);
                } catch (const std::bad_alloc &) {
                    join = false;   // write the entries one by one
                }
            }
            if (join) {
                uint32_t pos = 0;
                for (const Entry *e = first; e; e = e->next) {
                    memcpy(joined.data() + pos, e->data.data(), e->data.size());
                    pos += (uint32_t)e->data.size();
                }
                ok = callWriter(offset, joined.data(), total);
            } else {
                for (const Entry *e = first; e; e = e->next)
                    ok = callWriter(e->offset, e->data.data(), (uint32_t)e->data.size()) && ok;
            }
            if (joined.capacity() > (1u << 20))
                std::vector<uint8_t>().swap(joined);   // 32 workers: do not keep it
            l.relock();

            for (auto it = m_activeEnds.begin(); it != m_activeEnds.end(); ++it)
                if (*it == offset + total) {
                    m_activeEnds.erase(it);
                    break;
                }
            if (!ok) {
                m_failed = true;
                try {
                    m_lost.emplace_back(offset, offset + total);
                } catch (...) {
                    m_lostUnknown = true;
                }
            }
            m_bytes -= total;
            for (Entry *e = first; e;) {
                Entry *next = e->next;
                const auto at = e->pos;
                const EntryIt it = at->second;
                m_index.erase(at);
                m_entries.erase(it);
                e = next;
            }
            m_done.wakeAll();
        }
    }

    const Writer   m_writer;
    const size_t   m_budget;
    const uint32_t m_maxRun;

    QMutex         m_mutex;
    QWaitCondition m_work;   // an entry to write, or stopping
    QWaitCondition m_done;   // entries finished, or the next writer's turn
    std::list<Entry> m_entries;                          // accepted, not yet written; in seq order
    Index            m_index;                            // the same entries
    std::vector<std::pair<uint64_t, uint64_t>> m_lost;   // [begin, end) of failed writes
    std::vector<uint64_t> m_activeEnds;                  // end offset of each run being written
    size_t   m_bytes = 0;
    size_t   m_waiting = 0;        // entries no worker has taken yet
    size_t   m_wanted = 0;         // ... of them somebody waits for
    bool     m_waiterTurn = true;
    uint64_t m_nextSeq = 0;
    uint64_t m_nextTicket = 0;     // admission order of write()
    uint64_t m_serving = 0;
    bool     m_failed = false;        // a background write failed
    bool     m_lostUnknown = false;   // ... and its range is not in m_lost
    bool     m_stopping = false;
    std::vector<std::thread> m_threads;
};
