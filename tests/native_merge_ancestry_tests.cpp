#include "aowis/dvmdb/native_store.h"
#include "project_repository.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <cstdlib>

#include <unistd.h>

namespace {
using aowis::dvmdb::RevisionId;
using aowis::dvmdb::test::ProjectRepository;

using aowis::dvmdb::Bytes;
using aowis::dvmdb::Change;
using aowis::dvmdb::Hash;
using aowis::dvmdb::Key;
using aowis::dvmdb::MergeResult;
using aowis::dvmdb::MergeStatus;
using aowis::dvmdb::ModelChange;
using aowis::dvmdb::ModelRecord;
using aowis::dvmdb::Repository;

void expect(bool condition, const std::string& diagnostic) {
    if (!condition) throw std::runtime_error(diagnostic);
}

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const std::filesystem::path directory =
            std::filesystem::temp_directory_path() / "aowis-merge-ancestry-XXXXXX";
        std::string name = directory.string();
        char* created = ::mkdtemp(name.data());
        if (created == nullptr) throw std::runtime_error("cannot create temporary directory");
        this->path_ = created;
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(this->path_, error);
    }
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    const std::filesystem::path& path() const { return this->path_; }
private:
    std::filesystem::path path_;
};

Key key(std::uint32_t sequence) {
    Key result{};
    result[12] = static_cast<std::uint8_t>(sequence >> 24U);
    result[13] = static_cast<std::uint8_t>(sequence >> 16U);
    result[14] = static_cast<std::uint8_t>(sequence >> 8U);
    result[15] = static_cast<std::uint8_t>(sequence);
    return result;
}

Bytes value(std::uint32_t sequence) {
    const std::string encoded = "item-" + std::to_string(sequence);
    return Bytes(encoded.begin(), encoded.end());
}

// Parent lists read through the public revision API, memoized so the
// exhaustive oracle below costs one record read per revision.
class ParentCache final {
public:
    explicit ParentCache(ProjectRepository& repository) : repository_(repository) {}

    const std::vector<RevisionId>& parents(const RevisionId& id) {
        std::map<RevisionId, std::vector<RevisionId>>::iterator found = this->parents_.find(id);
        if (found == this->parents_.end()) {
            found = this->parents_.emplace(id, this->repository_.revision(id).parents).first;
        }
        return found->second;
    }

    std::set<RevisionId> fullAncestors(const RevisionId& tip) {
        std::set<RevisionId> result;
        std::vector<RevisionId> pending{tip};
        while (!pending.empty()) {
            const RevisionId current = pending.back();
            pending.pop_back();
            if (!result.insert(current).second) continue;
            for (const RevisionId& parent : parents(current)) pending.push_back(parent);
        }
        return result;
    }

private:
    ProjectRepository& repository_;
    std::map<RevisionId, std::vector<RevisionId>> parents_;
};

struct ExpectedMerge {
    MergeStatus status = MergeStatus::UpToDate;
    std::optional<RevisionId> base;
    bool ambiguous = false;
};

// Deliberately independent, exhaustive oracle: build both complete ancestry
// graphs and compare every common candidate against every other common
// candidate. The production algorithm instead prunes its source traversal.
ExpectedMerge expectedMerge(ProjectRepository& repository, const RevisionId& target, const RevisionId& source) {
    ParentCache graph(repository);
    const std::set<RevisionId> targetHistory = graph.fullAncestors(target);
    const std::set<RevisionId> sourceHistory = graph.fullAncestors(source);
    if (targetHistory.contains(source)) return {MergeStatus::UpToDate, source, false};
    if (sourceHistory.contains(target)) return {MergeStatus::FastForward, target, false};

    std::vector<RevisionId> common;
    for (const RevisionId& candidate : targetHistory) {
        if (sourceHistory.contains(candidate)) common.push_back(candidate);
    }
    expect(!common.empty(), "fixture contains unrelated initial histories");
    std::vector<RevisionId> lowest;
    for (const RevisionId& candidate : common) {
        bool dominated = false;
        for (const RevisionId& other : common) {
            if (candidate == other) continue;
            if (graph.fullAncestors(other).contains(candidate)) {
                dominated = true;
                break;
            }
        }
        if (!dominated) lowest.push_back(candidate);
    }
    if (lowest.size() > 1) return {MergeStatus::UpToDate, std::nullopt, true};
    expect(lowest.size() == 1, "oracle could not find a unique merge base");
    return {MergeStatus::Merged, lowest.front(), false};
}

std::uint32_t randomValue(std::uint32_t& state) {
    state ^= state << 13U;
    state ^= state >> 17U;
    state ^= state << 5U;
    return state;
}

void makeCommit(ProjectRepository& repository, const std::string& branch,
                std::uint32_t sequence, bool modelIndexed) {
    if (modelIndexed) {
        const ModelRecord record{1, {}, value(sequence)};
        (void)repository.commitModel(branch,
                                    std::vector<ModelChange>{{key(sequence), record}});
    } else {
        (void)repository.commit(branch, std::vector<Change>{{key(sequence), value(sequence)}});
    }
}

void checkMerge(ProjectRepository& repository, const std::string& target,
                const std::string& source) {
    const RevisionId before = repository.head(target);
    const RevisionId incoming = repository.head(source);
    const ExpectedMerge expected = expectedMerge(repository, before, incoming);
    if (expected.ambiguous) {
        if (repository.revision(before).modelIndexed) {
            // Model-indexed criss-cross: merged against the in-memory VIRTUAL
            // base of all lowest common ancestors (no single stored base).
            const MergeResult actual = repository.merge(target, source);
            expect(actual.status == MergeStatus::Merged && !actual.base &&
                   actual.conflicts.empty() && actual.resultHead.has_value() &&
                   repository.revision(*actual.resultHead).parents ==
                       std::vector<RevisionId>({before, incoming}),
                   "model-indexed criss-cross did not merge against a virtual base");
            // Commits only add distinct UUIDs: the merge holds exactly the
            // records of both tips.
            for (std::uint32_t sequence = 1; sequence <= 128; ++sequence) {
                const bool expectedPresent =
                    repository.getModelAt(before, key(sequence)).has_value() ||
                    repository.getModelAt(incoming, key(sequence)).has_value();
                expect(repository.getModelAt(*actual.resultHead, key(sequence)).has_value() ==
                           expectedPresent,
                       "virtual-base merge lost or invented a record");
            }
            expect(repository.head(source) == incoming, "merge modified source branch");
            return;
        }
        bool rejected = false;
        try {
            (void)repository.merge(target, source);
        } catch (const std::runtime_error& error) {
            rejected = std::string(error.what()).find("multiple independent merge bases") !=
                       std::string::npos;
        }
        expect(rejected, "criss-cross ancestry was not rejected");
        expect(repository.head(target) == before, "ambiguous merge modified target");
        return;
    }
    const MergeResult actual = repository.merge(target, source);
    expect(actual.status == expected.status, "incorrect merge status");
    expect(expected.base && actual.base == *expected.base, "incorrect merge base");
    expect(actual.targetBefore == before && actual.sourceHead == incoming,
           "merge returned incorrect original branch heads");
    expect(repository.head(source) == incoming, "merge modified source branch");
    if (expected.status == MergeStatus::Merged) {
        expect(actual.conflicts.empty(), "independent UUID edits unexpectedly conflicted");
        expect(actual.resultHead.has_value() &&
               repository.revision(*actual.resultHead).parents ==
                   std::vector<RevisionId>({before, incoming}),
               "merge did not record both parents");
        expect(repository.head(target) == *actual.resultHead,
               "merge did not publish revision");
    } else if (expected.status == MergeStatus::FastForward) {
        expect(repository.head(target) == incoming, "fast forward lost source identity");
    } else {
        expect(repository.head(target) == before, "up-to-date merge altered head");
    }
}

void testRandomizedMergeDag(bool modelIndexed) {
    TemporaryDirectory temporary;
    ProjectRepository repository(temporary.path() / "repo");
    repository.createBranch("b0");
    makeCommit(repository, "b0", 1, modelIndexed);
    const std::array<std::string, 5> branches{"b0", "b1", "b2", "b3", "b4"};
    for (std::size_t index = 1; index < branches.size(); ++index) {
        repository.createBranch(branches[index], "b0");
    }
    std::uint32_t state = modelIndexed ? 0x13ea347dU : 0xb6f84912U;
    std::uint32_t sequence = 2;
    for (int operation = 0; operation < 64; ++operation) {
        const std::size_t target = randomValue(state) % branches.size();
        if (operation < 8 || randomValue(state) % 4U != 0U) {
            makeCommit(repository, branches[target], sequence++, modelIndexed);
        } else {
            std::size_t source = randomValue(state) % branches.size();
            if (source == target) source = (source + 1U) % branches.size();
            checkMerge(repository, branches[target], branches[source]);
        }
        if (operation % 13 == 0) {
            checkMerge(repository, branches[0], branches[0]);
        }
    }
    for (std::size_t target = 0; target < branches.size(); ++target) {
        for (std::size_t source = 0; source < branches.size(); ++source) {
            if (target != source) {
                checkMerge(repository, branches[target], branches[source]);
            }
        }
    }
    (void)repository.verifyRepository();
}

void testCrissCross() {
    TemporaryDirectory temporary;
    ProjectRepository repository(temporary.path() / "repo");
    repository.createBranch("main");
    makeCommit(repository, "main", 1, false);
    repository.createBranch("left", "main");
    repository.createBranch("right", "main");
    makeCommit(repository, "left", 2, false);
    makeCommit(repository, "right", 3, false);
    repository.createBranch("left-base", "left");
    checkMerge(repository, "left", "right");
    checkMerge(repository, "right", "left-base");
    checkMerge(repository, "left", "right"); // exactly two independent merge bases
    (void)repository.verifyRepository();
}

// The same shape with model-indexed revisions merges against a virtual base.
void testModelCrissCross() {
    TemporaryDirectory temporary;
    ProjectRepository repository(temporary.path() / "repo");
    repository.createBranch("main");
    makeCommit(repository, "main", 1, true);
    repository.createBranch("left", "main");
    repository.createBranch("right", "main");
    makeCommit(repository, "left", 2, true);
    makeCommit(repository, "right", 3, true);
    repository.createBranch("left-base", "left");
    checkMerge(repository, "left", "right");
    checkMerge(repository, "right", "left-base");
    makeCommit(repository, "left", 4, true);
    makeCommit(repository, "right", 5, true);
    checkMerge(repository, "left", "right"); // two independent merge bases
    (void)repository.verifyRepository();
}

void testDominatedCommonFrontier() {
    TemporaryDirectory temporary;
    ProjectRepository repository(temporary.path() / "repo");
    repository.createBranch("main");
    makeCommit(repository, "main", 1, false);
    repository.createBranch("old", "main");
    makeCommit(repository, "main", 2, false);
    const RevisionId expectedBase = repository.head("main");
    repository.createBranch("feature", "main");
    makeCommit(repository, "main", 3, false);
    makeCommit(repository, "old", 4, false);
    makeCommit(repository, "feature", 5, false);
    // 'feature' now has one path through the newer common revision and a
    // second path through an older one. Only the newer common node is a
    // lowest common ancestor, even if traversal visits the older one first.
    checkMerge(repository, "feature", "old");
    const MergeResult result = repository.merge("main", "feature");
    expect(result.status == MergeStatus::Merged && result.base == expectedBase,
           "dominated common-frontier candidate chosen as a merge base");
    checkMerge(repository, "feature", "old");
    (void)repository.verifyRepository();
}

void testLongSharedHistory() {
    TemporaryDirectory temporary;
    ProjectRepository repository(temporary.path() / "repo");
    repository.createBranch("main");
    for (std::uint32_t sequence = 1; sequence <= 260; ++sequence) {
        makeCommit(repository, "main", sequence, false);
    }
    const RevisionId fork = repository.head("main");
    repository.createBranch("feature", "main");
    for (std::uint32_t sequence = 261; sequence <= 295; ++sequence) {
        makeCommit(repository, "main", sequence, false);
    }
    for (std::uint32_t sequence = 296; sequence <= 330; ++sequence) {
        makeCommit(repository, "feature", sequence, false);
    }
    const MergeResult merged = repository.merge("main", "feature");
    expect(merged.status == MergeStatus::Merged && merged.base == fork,
           "deeply shared history yielded incorrect base");
    checkMerge(repository, "main", "feature");
    makeCommit(repository, "feature", 331, false);
    checkMerge(repository, "main", "feature");
    (void)repository.verifyRepository();
}

} // namespace

int main() {
    try {
        {
            testRandomizedMergeDag(false);
            testRandomizedMergeDag(true);
            testCrissCross();
            testModelCrissCross();
            testDominatedCommonFrontier();
            testLongSharedHistory();
        }
        std::cout << "Merge ancestry: exhaustive oracle, deterministic DAGs, criss-cross, "
                     "and long shared history passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "Merge ancestry test failed: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
