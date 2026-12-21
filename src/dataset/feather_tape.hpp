#pragma once

#include "population/tape.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dataset {

[[nodiscard]] std::vector<std::string> ListFeatherSymbols(const std::string& path);

// Adapter: Databento bbo-1m and mbp Feather deliveries → population::Tape.
//
// Each row is one snapshot. Columns bid_px_00 / ask_px_00 are the best prices.
// bid_px_01, bid_px_02, … are the deeper L2 levels when the file has them.
// A side ends at the first missing column or UNDEF price. Each tape yields one
// `symbol`. Each reader loads its own delivery metadata and holds at most
// one open part and its current record batch. Separate readers can replay
// the same files concurrently. ts_ns = ts_recv.
//
// `path` may be:
//   - a part file (…/part-00000.feather), sidecars read from its directory;
//   - a delivery dir with manifest.json (+ source-metadata.json);
//   - any dir above that (e.g. data/ or data/20251113/): deliveries are replayed
//     in path name order, days without `symbol` are skipped.
class FeatherBboTape final : public population::Tape {
public:
    FeatherBboTape(std::string path, std::string symbol);
    ~FeatherBboTape() override;

    [[nodiscard]] const std::string& path() const noexcept { return path_; }

    [[nodiscard]] std::uint64_t StartTs() const override;
    [[nodiscard]] const std::string& FirstSymbol() const override;
    [[nodiscard]] std::optional<population::SnapshotEvent> Next() override;
    [[nodiscard]] bool NextInto(population::SnapshotEvent& out) override;

private:
    struct Stream;
    friend std::vector<std::string> ListFeatherSymbols(const std::string& path);
    friend class FeatherJournal;

    struct DirMeta;

    struct ListedPart {
        std::filesystem::path file;
        std::shared_ptr<const DirMeta> meta;
    };

    [[nodiscard]] static std::shared_ptr<const DirMeta> LoadDir(const std::filesystem::path& dir);
    static void CollectInto(const std::filesystem::path& dir, std::vector<ListedPart>& out);
    void CollectParts(const std::filesystem::path& dir);
    [[nodiscard]] bool ReadOneInto(population::SnapshotEvent& out);

    std::string path_;
    std::string symbol_;
    std::vector<ListedPart> parts_;
    std::unique_ptr<Stream> stream_;
    std::uint64_t seq_ = 0;
    population::SnapshotEvent pending_;
    bool has_pending_ = false;
};

[[nodiscard]] inline population::TapePtr MakeFeatherBboTape(std::string path, std::string symbol) {
    return std::make_unique<FeatherBboTape>(std::move(path), std::move(symbol));
}

// One forward cursor over every symbol in a delivery. No per-symbol seek:
// a row is yielded when the scan reaches it.
class FeatherJournal {
public:
    explicit FeatherJournal(std::string path);
    ~FeatherJournal();

    [[nodiscard]] bool Next(std::string& symbol, population::SnapshotEvent& out);

private:
    struct Body;
    std::unique_ptr<Body> body_;
};

}  // namespace dataset
