#include "aowis/dvmdb/hydraulic_distribution_network_persistence.h"
#include "aowis/dvmdb/map_annotation_persistence.h"
#include "aowis/dvmdb/map_annotation_snapshot_validation.h"
#include "aowis/dvmdb/revision_record.h"
#include "aowis/dvmdb/storage_error.h"
#include <aowis/model/edit/hydraulic_distribution_root_edit.h>
#include <aowis/model/serialization/model_codec.h>

#include <aowis/dvmdb/model_validation.h>
#include <aowis/dvmdb/model_field_merge.h>
#include <aowis/model/serialization/model_field_merge.h>

#include <QDataStream>
#include <QCryptographicHash>
#include <QHash>
#include <QIODevice>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <array>
#include <functional>
#include <limits>
#include <initializer_list>
#include <iterator>
#include <set>
#include <map>
#include <memory>
#include <type_traits>
#include <stdexcept>
#include <utility>

namespace aowis::dvmdb::hydraulic {
namespace {

// Persist all 17 canonical hydraulic entity types using native numeric
// kind IDs for the native engine. The original junction/pipe
// kinds are now in the reserved 201..217 range. These are NOT public stable wire type tags.
#define AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(X) \
    X(pipe_materials, HydraulicPipeMaterial, 208) \
    X(patterns_time, HydraulicPatternTime, 209) \
    X(curves_tank_volume, HydraulicCurveTankVolume, 210) \
    X(curves_pump_head, HydraulicCurvePumpHead, 211) \
    X(curves_pump_efficiency, HydraulicCurvePumpEfficiency, 212) \
    X(curves_valve_headloss, HydraulicCurveValveHeadloss, 213) \
    X(curves_valve_characteristic, HydraulicCurveValveCharacteristic, 214) \
    X(curves_generic, HydraulicCurveGeneric, 215) \
    X(nodes_reservoirs, HydraulicNodeReservoir, 202) \
    X(nodes_junctions, HydraulicNodeJunction, junctionKind) \
    X(nodes_tanks, HydraulicNodeTank, 203) \
    X(demand_points, HydraulicDemandPoint, 207) \
    X(links_pipes, HydraulicLinkPipe, pipeKind) \
    X(links_pumps, HydraulicLinkPump, 205) \
    X(links_valves, HydraulicLinkValve, 206) \
    X(controls_simple, HydraulicControlSimple, 216) \
    X(controls_rules, HydraulicControlRule, 217)

constexpr quint32 manifestMagic = 0x414E5835U;
constexpr quint32 manifestVersion = 3; // pre-release format: chunk references, not flat lists
constexpr quint32 chunkMagic = 0x41434B32U; // ACK2
// Version 2: chunk members are a set, stored in canonical UUID order
// (aowis::model::canonicalUuidLess). Version 1 (insertion order) is rejected.
constexpr quint32 chunkVersion = 2;
constexpr std::size_t collectionCount = 17;
constexpr qsizetype maxManifestBytes = 256 * 1024 * 1024;
constexpr qsizetype chunkCapacity = 256;
constexpr std::uint16_t chunkKind = 101;

struct Manifest {
    NetworkHydraulicDistribution metadata;
    // Populated only by manifestFor()/loadMembersAtRevision(), never serialized
    // inline. Loaded member lists are in canonical UUID order: a collection is
    // a set, and its chunk layout never shows through as an order.
    std::array<QList<QUuid>, collectionCount> members;
    std::array<QList<QUuid>, collectionCount> chunks;
    std::array<quint32, collectionCount> nextChunk{};
};

struct MemberChunk {
    QUuid network;
    std::size_t collection = 0;
    QList<QUuid> members;
};

void clearCollections(NetworkHydraulicDistribution& network) {
#define CLEAR(name, type, kind) network.name.clear();
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(CLEAR)
#undef CLEAR
}

QByteArray encodeManifest(const Manifest& manifest) {
    QByteArray output;
    QDataStream stream(&output, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    const QByteArray metadata = aowis::dvmdb::ModelCodec<NetworkHydraulicDistribution>::encode(manifest.metadata);
    if (metadata.isEmpty()) throw StorageError(StorageErrorKind::Internal, "cannot encode hydraulic distribution network metadata");
    stream << manifestMagic << manifestVersion << metadata;
    for (std::size_t index = 0; index < collectionCount; ++index) {
        stream << manifest.nextChunk[index] << manifest.chunks[index];
    }
    if (stream.status() != QDataStream::Ok || output.size() > maxManifestBytes)
        throw StorageError(StorageErrorKind::LimitExceeded, "hydraulic distribution network manifest exceeds encoding limit");
    return output;
}

Manifest decodeManifest(const QByteArray& bytes) {
    if (bytes.size() > maxManifestBytes) throw StorageError(StorageErrorKind::LimitExceeded, "hydraulic distribution network manifest too large");
    QDataStream stream(bytes);
    stream.setVersion(QDataStream::Qt_6_0);
    quint32 magic = 0;
    quint32 version = 0;
    QByteArray metadata;
    stream >> magic >> version >> metadata;
    if (stream.status() != QDataStream::Ok || magic != manifestMagic || version != manifestVersion)
        throw StorageError(StorageErrorKind::Corruption, "unsupported hydraulic distribution network manifest");
    QString error;
    std::optional<NetworkHydraulicDistribution> decoded = aowis::dvmdb::ModelCodec<NetworkHydraulicDistribution>::decode(metadata, &error);
    if (!decoded) throw StorageError(StorageErrorKind::Corruption, "invalid hydraulic distribution network metadata: " + error.toStdString());
    Manifest result;
    result.metadata = std::move(*decoded);
#define CHECK_EMPTY(name, type, kind) \
    if (!result.metadata.name.isEmpty()) throw StorageError(StorageErrorKind::Corruption, "network metadata contains inline " #name);
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(CHECK_EMPTY)
#undef CHECK_EMPTY
    std::set<Key> seen;
    for (std::size_t index = 0; index < collectionCount; ++index) {
        stream >> result.nextChunk[index] >> result.chunks[index];
        for (const QUuid& id : result.chunks[index]) {
            if (id.isNull() || id == result.metadata.uuid || !seen.insert(keyFromUuid(id)).second)
                throw StorageError(StorageErrorKind::Corruption, "duplicate/invalid hydraulic membership chunk ID");
        }
        if (result.chunks[index].size() > result.nextChunk[index])
            throw StorageError(StorageErrorKind::Corruption, "invalid hydraulic membership chunk serial");
    }
    if (stream.status() != QDataStream::Ok || !stream.atEnd())
        throw StorageError(StorageErrorKind::Corruption, "truncated or trailing hydraulic manifest bytes");
    return result;
}

QUuid chunkUuid(const QUuid& network, std::size_t collection, quint32 serial) {
    QByteArray seed("aowis-network-member-chunk-v2");
    seed.append(network.toRfc4122());
    for (int shift = 24; shift >= 0; shift -= 8) seed.append(static_cast<char>((collection >> shift) & 255U));
    for (int shift = 24; shift >= 0; shift -= 8) seed.append(static_cast<char>((serial >> shift) & 255U));
    QByteArray digest = QCryptographicHash::hash(seed, QCryptographicHash::Sha256).left(16);
    digest[6] = static_cast<char>((static_cast<unsigned char>(digest[6]) & 0x0fU) | 0x80U);
    digest[8] = static_cast<char>((static_cast<unsigned char>(digest[8]) & 0x3fU) | 0x80U);
    return QUuid::fromRfc4122(digest);
}

bool canonicalUuidOrder(const QUuid& first, const QUuid& second) {
    return aowis::model::canonicalUuidLess(first, second);
}

void sortCanonically(QList<QUuid>& ids) {
    std::sort(ids.begin(), ids.end(), canonicalUuidOrder);
}

// A chunk holds an unordered set of members: writers may append anywhere,
// the stored bytes are always in canonical UUID order.
ModelRecord encodeChunk(const MemberChunk& chunk) {
    if (chunk.network.isNull() || chunk.collection >= collectionCount ||
        chunk.members.isEmpty() || chunk.members.size() > chunkCapacity)
        throw StorageError(StorageErrorKind::Corruption, "invalid membership chunk");
    QList<QUuid> members = chunk.members;
    sortCanonically(members);
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream << chunkMagic << chunkVersion << chunk.network << quint32(chunk.collection) << members;
    if (stream.status() != QDataStream::Ok) throw StorageError(StorageErrorKind::Internal, "membership chunk encoding failed");
    ModelRecord record;
    record.kind = chunkKind;
    record.payload = bytesFromQByteArray(bytes);
    std::set<Key> unique;
    for (const QUuid& id : chunk.members) {
        if (id.isNull() || id == chunk.network || !unique.insert(keyFromUuid(id)).second)
            throw StorageError(StorageErrorKind::Corruption, "invalid or duplicate member in chunk");
    }
    record.references.assign(unique.begin(), unique.end());
    return record;
}

MemberChunk decodeChunk(const ModelRecord& record, const QUuid& network, std::size_t collection) {
    if (record.kind != chunkKind) throw StorageError(StorageErrorKind::Corruption, "wrong membership chunk kind");
    QDataStream stream(qByteArrayFromBytes(record.payload));
    stream.setVersion(QDataStream::Qt_6_0);
    quint32 magic = 0;
    quint32 version = 0;
    quint32 ordinal = 0;
    MemberChunk chunk;
    stream >> magic >> version >> chunk.network >> ordinal >> chunk.members;
    chunk.collection = ordinal;
    if (stream.status() != QDataStream::Ok || !stream.atEnd() || magic != chunkMagic ||
        version != chunkVersion || chunk.network != network || ordinal != collection)
        throw StorageError(StorageErrorKind::Corruption, "invalid membership chunk payload");
    // Canonical bytes only: strictly ascending (which also excludes duplicates).
    for (qsizetype index = 1; index < chunk.members.size(); ++index)
        if (!canonicalUuidOrder(chunk.members.at(index - 1), chunk.members.at(index)))
            throw StorageError(StorageErrorKind::Corruption, "membership chunk is not in canonical UUID order");
    if (encodeChunk(chunk).references != record.references)
        throw StorageError(StorageErrorKind::Corruption, "membership chunk reference index mismatch");
    return chunk;
}

std::vector<Key> chunkKeys(const Manifest& manifest) {
    std::set<Key> keys;
    for (const QList<QUuid>& group : manifest.chunks)
        for (const QUuid& id : group) keys.insert(keyFromUuid(id));
    return std::vector<Key>(keys.begin(), keys.end());
}

void checkRoot(const Manifest& manifest, const ModelRecord& root) {
    if (root.kind != hydraulicDistributionNetworkKind || root.references != chunkKeys(manifest))
        throw StorageError(StorageErrorKind::Corruption, "hydraulic root/chunk references disagree");
}

// Resolve every chunk against the caller's chosen snapshot. Writers retain
// branch-based reads during preparation (their commit checks expectedHead),
// while public readers always supply one immutable revision.
// maxMembers bounds untrusted listings: chunks hold at most chunkCapacity
// members, so at most one chunk beyond the limit is ever decoded.
template<typename ReadModel>
void loadMembersUsing(ReadModel readModel, Manifest& manifest,
                      std::optional<std::size_t> onlyCollection = std::nullopt,
                      std::size_t maxMembers = std::numeric_limits<std::size_t>::max()) {
    std::set<Key> seen;
    for (std::size_t index = 0; index < collectionCount; ++index) {
        if (onlyCollection && *onlyCollection != index) continue;
        for (const QUuid& id : manifest.chunks[index]) {
            const std::optional<ModelRecord> record = readModel(keyFromUuid(id));
            if (!record) throw StorageError(StorageErrorKind::Corruption, "missing hydraulic membership chunk");
            const MemberChunk chunk = decodeChunk(*record, manifest.metadata.uuid, index);
            for (const QUuid& member : chunk.members) {
                if (!seen.insert(keyFromUuid(member)).second)
                    throw StorageError(StorageErrorKind::Corruption, "duplicate network member");
                manifest.members[index].append(member);
            }
            if (static_cast<std::size_t>(manifest.members[index].size()) > maxMembers)
                throw StorageError(StorageErrorKind::LimitExceeded,
                                   "hydraulic entity collection exceeds the requested limit");
        }
        // A collection is a set: report it in canonical order, independent of
        // which chunk holds a member (MODEL's canonical network order).
        sortCanonically(manifest.members[index]);
    }
}

void loadMembersAtRevision(Repository& repository, const ProjectId& project,
                             const RevisionId& revisionId, Manifest& manifest,
                             std::optional<std::size_t> onlyCollection = std::nullopt,
                             std::size_t maxMembers = std::numeric_limits<std::size_t>::max()) {
    loadMembersUsing([&repository, &project, &revisionId](const Key& key) {
        return repository.getModelAtRevision(project, revisionId, key);
    }, manifest, onlyCollection, maxMembers);
}

std::set<Key> memberKeys(const Manifest& manifest) {
    std::set<Key> keys;
    for (const QList<QUuid>& group : manifest.members) {
        for (const QUuid& id : group) {
            const Key key = keyFromUuid(id);
            if (id.isNull() || id == manifest.metadata.uuid || !keys.insert(key).second)
                throw StorageError(StorageErrorKind::InvalidInput, "duplicate or network-owned hydraulic entity UUID");
        }
    }
    return keys;
}

// A root owns a chunk; a chunk owns the entity. Validate both links before
// using the reverse-reference index to establish network ownership.
template<typename ReadModel, typename ReadReferrers>
std::optional<Key> ownerChunkUsing(ReadModel readModel, ReadReferrers readReferrers,
                                    const QUuid& network, const Key& member) {
    const std::optional<ModelRecord> root = readModel(keyFromUuid(network));
    if (!root || root->kind != hydraulicDistributionNetworkKind) return std::nullopt;
    std::optional<Key> found;
    for (const Key& parent : readReferrers(member)) {
        const std::optional<ModelRecord> candidate = readModel(parent);
        if (!candidate || candidate->kind != chunkKind) continue;
        if (!std::binary_search(root->references.begin(), root->references.end(), parent)) continue;
        const Manifest manifest = decodeManifest(qByteArrayFromBytes(root->payload));
        bool declared = false;
        for (std::size_t group = 0; group < collectionCount; ++group) {
            if (manifest.chunks[group].contains(uuidFromKey(parent))) {
                const MemberChunk owned = decodeChunk(*candidate, network, group);
                if (!owned.members.contains(uuidFromKey(member)))
                    throw StorageError(StorageErrorKind::Corruption, "reverse index claims member absent from chunk");
                declared = true;
                break;
            }
        }
        if (!declared) throw StorageError(StorageErrorKind::Corruption, "root references undeclared membership chunk");
        if (found) throw StorageError(StorageErrorKind::Corruption, "entity owned by multiple membership chunks");
        found = parent;
    }
    return found;
}

std::optional<Key> ownerChunkAtRevision(Repository& repository, const ProjectId& project,
                                          const RevisionId& revisionId,
                                          const QUuid& network, const Key& member) {
    return ownerChunkUsing([&repository, &project, &revisionId](const Key& key) {
        return repository.getModelAtRevision(project, revisionId, key);
    }, [&repository, &project, &revisionId](const Key& key) {
        return repository.referencingModelAtRevision(project, revisionId, key);
    }, network, member);
}

// Rebuild membership chunks from a complete in-memory model. Used for full
// save and conservative fallback; fast membership edits only touch one chunk.
void buildChunks(Manifest& manifest, std::vector<ModelChange>& changes) {
    for (std::size_t collection = 0; collection < collectionCount; ++collection) {
        QList<QUuid> all = manifest.members[collection];
        sortCanonically(all);
        for (qsizetype offset = 0; offset < all.size(); offset += chunkCapacity) {
            const QUuid id = chunkUuid(manifest.metadata.uuid, collection, manifest.nextChunk[collection]++);
            manifest.chunks[collection].append(id);
            MemberChunk chunk{manifest.metadata.uuid, collection, all.mid(offset, chunkCapacity)};
            changes.push_back(ModelChange{keyFromUuid(id), encodeChunk(chunk)});
        }
    }
}

// The native hydraulic validator gives the semantic relationships, including
// demand patterns, pipe material, controls, and MSX references. Nested MSX
// entities are *inside* the network metadata and must not become external
// object dependencies; only top-level persisted model members are indexed.
// Sort fixed-size UUID edges instead of maintaining one Qt hash/set allocation
// per source. This is particularly important for 100k+ pipe imports. The
// canonical validator has already checked all edges in this graph.
using Dependency = std::pair<Key, Key>;
using DependencyIndex = std::vector<Dependency>;

DependencyIndex indexedDependencies(
    const QVector<aowis::dvmdb::HydraulicDependency>& dependencies,
    const std::set<Key>& members) {
    DependencyIndex result;
    result.reserve(static_cast<std::size_t>(dependencies.size()));
    for (const aowis::dvmdb::HydraulicDependency& dependency : dependencies) {
        if (dependency.source_uuid.isNull() || dependency.target_uuid.isNull()) continue;
        const Key source = keyFromUuid(dependency.source_uuid);
        const Key target = keyFromUuid(dependency.target_uuid);
        if (members.contains(source) && members.contains(target))
            result.emplace_back(source, target);
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

std::vector<Key> entityReferences(const DependencyIndex& references, const Key& source) {
    const Dependency first{source, Key{}};
    DependencyIndex::const_iterator it = std::lower_bound(references.begin(), references.end(), first);
    std::vector<Key> result;
    while (it != references.end() && it->first == source) {
        result.push_back(it->second);
        ++it;
    }
    return result;
}

template<typename T>
void addEntities(const QList<T>& entities, std::uint16_t kind,
                 const DependencyIndex& references,
                 std::vector<ModelChange>& changes) {
    for (const T& entity : entities) {
        ModelRecord record;
        record.kind = kind;
        record.payload = bytesFromQByteArray(aowis::dvmdb::ModelCodec<T>::encode(entity));
        if (record.payload.empty()) throw StorageError(StorageErrorKind::Internal, "cannot encode hydraulic model entity");
        const Key key = keyFromUuid(entity.uuid);
        record.references = entityReferences(references, key);
        changes.push_back(ModelChange{key, std::move(record)});
    }
}

template<typename T>
void restoreEntities(Repository& repository, const ProjectId& project,
                       const RevisionId& revisionId, const QList<QUuid>& ids,
                       std::uint16_t kind, QList<T>& output,
                       std::vector<std::pair<Key, Key>>& storedReferences) {
    for (const QUuid& uuid : ids) {
        const std::optional<ModelRecord> record =
            repository.getModelAtRevision(project, revisionId, keyFromUuid(uuid));
        if (!record || record->kind != kind)
            throw StorageError(StorageErrorKind::Corruption, "missing or wrong-type hydraulic entity");
        QString error;
        std::optional<T> entity = ModelCodec<T>::decode(qByteArrayFromBytes(record->payload), &error);
        if (!entity || entity->uuid != uuid)
            throw StorageError(StorageErrorKind::Corruption,
                               "invalid hydraulic entity payload: " + error.toStdString());
        for (const Key& target : record->references)
            storedReferences.emplace_back(keyFromUuid(uuid), target);
        output.append(std::move(*entity));
    }
}

// Build the membership/index representation shared by whole-network saves
// and edit-oriented commits. The manifest never duplicates entity payloads.
Manifest manifestFor(const NetworkHydraulicDistribution& network) {
    Manifest result;
    result.metadata = network;
    clearCollections(result.metadata);
    std::size_t ordinal = 0;
#define LIST_IDS(name, type, kind) \
    for (const type& item : network.name) result.members[ordinal].append(item.uuid); \
    ++ordinal;
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(LIST_IDS)
#undef LIST_IDS
    return result;
}

// Map UUIDs to the collection that owns them. The memberKeys check also
// rejects UUID collisions across different collections and with the root.
std::map<Key, std::size_t> collectionOwners(const Manifest& manifest) {
    memberKeys(manifest);
    std::map<Key, std::size_t> owners;
    for (std::size_t i = 0; i < manifest.members.size(); ++i) {
        for (const QUuid& id : manifest.members[i]) owners.emplace(keyFromUuid(id), i);
    }
    return owners;
}

void applyEntityChange(NetworkHydraulicDistribution& network, const HydraulicEntityChange& change,
                       std::size_t collection) {
    std::size_t ordinal = 0;
#define APPLY_EDIT(name, type, kind) \
    if (collection == ordinal) { \
        QList<type>& list = network.name; \
        qsizetype found = -1; \
        for (qsizetype i = 0; i < list.size(); ++i) { \
            if (list[i].uuid == change.uuid) { found = i; break; } \
        } \
        if (!change.value) { \
            if (found < 0) throw StorageError(StorageErrorKind::Internal, "hydraulic entity not found for deletion"); \
            list.removeAt(found); \
        } else { \
            const type* value = std::get_if<type>(&*change.value); \
            if (value == nullptr) throw StorageError(StorageErrorKind::Internal, "hydraulic entity kind mismatch"); \
            if (found >= 0) list[found] = *value; \
            else list.append(*value); \
        } \
        return; \
    } \
    ++ordinal;
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(APPLY_EDIT)
#undef APPLY_EDIT
    throw StorageError(StorageErrorKind::Internal, "unknown hydraulic entity collection");
}

// The canonical validator currently checks UUID identity, cross-object
// references, demand-point pipe allocation and MSX metadata. The only safe
// bypass is an explicitly whitelisted payload edit that cannot modify *any*
// of these inputs. Compare canonical bytes after copying selected fields from
// the proposed value into the already validated stored value. A newly added
// model field therefore falls back to full validation automatically.
bool scalarOnlyChange(const HydraulicEntity& proposed, const ModelRecord& old,
                      const QUuid& uuid) {
    if (const HydraulicLinkPipe* changed = std::get_if<HydraulicLinkPipe>(&proposed)) {
        if (old.kind != pipeKind) return false;
        QString error;
        const std::optional<HydraulicLinkPipe> prior = ModelCodec<HydraulicLinkPipe>::decode(
            qByteArrayFromBytes(old.payload), &error);
        if (!prior || prior->uuid != uuid) return false;
        HydraulicLinkPipe expected = *prior;
        expected.diameter_mm = changed->diameter_mm;
        expected.length_calculated_m = changed->length_calculated_m;
        expected.length_measured_m = changed->length_measured_m;
        expected.roughness_hazen_williams = changed->roughness_hazen_williams;
        expected.roughness_darcy_weisbach_mm = changed->roughness_darcy_weisbach_mm;
        expected.roughness_chezy_manning = changed->roughness_chezy_manning;
        expected.minor_loss_coefficient = changed->minor_loss_coefficient;
        // No endpoint, material, metadata or other structural edit is allowed.
        return ModelCodec<HydraulicLinkPipe>::encode(expected) ==
               ModelCodec<HydraulicLinkPipe>::encode(*changed);
    }
    if (const HydraulicNodeJunction* changed = std::get_if<HydraulicNodeJunction>(&proposed)) {
        if (old.kind != junctionKind) return false;
        QString error;
        const std::optional<HydraulicNodeJunction> prior = ModelCodec<HydraulicNodeJunction>::decode(
            qByteArrayFromBytes(old.payload), &error);
        if (!prior || prior->uuid != uuid) return false;
        HydraulicNodeJunction expected = *prior;
        expected.elevation_m = changed->elevation_m;
        expected.terrain_elevation_m = changed->terrain_elevation_m;
        expected.elevation_offset_m = changed->elevation_offset_m;
        return ModelCodec<HydraulicNodeJunction>::encode(expected) ==
               ModelCodec<HydraulicNodeJunction>::encode(*changed);
    }
    return false;
}

// Exactly match the canonical validator's reference extraction for the two
// scalar-edit types. An invalid or noncanonical old reference index must not
// be propagated by the fast path, even if the new payload changes no links.
std::vector<Key> scalarReferences(const HydraulicEntity& entity) {
    std::vector<Key> references;
    const auto append = [&references](const QUuid& id) {
        if (!id.isNull()) references.push_back(keyFromUuid(id));
    };
    if (const HydraulicLinkPipe* pipe = std::get_if<HydraulicLinkPipe>(&entity)) {
        append(pipe->node_uuid_from);
        append(pipe->node_uuid_to);
        append(pipe->material_uuid);
    } else if (const HydraulicNodeJunction* node = std::get_if<HydraulicNodeJunction>(&entity)) {
        for (const HydraulicDemand& demand : node->demands) append(demand.pattern_uuid);
        append(node->quality_source.pattern_uuid);
    }
    std::sort(references.begin(), references.end());
    references.erase(std::unique(references.begin(), references.end()), references.end());
    return references;
}

// The first eight collections are reference-free catalogue entries. The
// canonical hydraulic validator only registers their UUIDs and checks typed
// references *from other entities*. Their own fields never affect structural
// validation; incoming references are unchanged by an in-place update.
// Decode the old record before trusting this invariant on the indexed path.
bool validCatalogueRecord(const ModelRecord& record, const QUuid& uuid) {
    if (record.kind < 208 || record.kind > 215 || !record.references.empty()) return false;
    const QByteArray bytes = qByteArrayFromBytes(record.payload);
    switch (record.kind) {
#define CHECK_CATALOG(name, type, kind) \
        case kind: { \
            const std::optional<type> decoded = ModelCodec<type>::decode(bytes); \
            return decoded && decoded->uuid == uuid; \
        }
        CHECK_CATALOG(pipe_materials, HydraulicPipeMaterial, 208)
        CHECK_CATALOG(patterns_time, HydraulicPatternTime, 209)
        CHECK_CATALOG(curves_tank_volume, HydraulicCurveTankVolume, 210)
        CHECK_CATALOG(curves_pump_head, HydraulicCurvePumpHead, 211)
        CHECK_CATALOG(curves_pump_efficiency, HydraulicCurvePumpEfficiency, 212)
        CHECK_CATALOG(curves_valve_headloss, HydraulicCurveValveHeadloss, 213)
        CHECK_CATALOG(curves_valve_characteristic, HydraulicCurveValveCharacteristic, 214)
        CHECK_CATALOG(curves_generic, HydraulicCurveGeneric, 215)
#undef CHECK_CATALOG
        default: return false;
    }
}

// For existing reservoirs, tanks, pumps and valves, the canonical validator
// currently inspects UUID identity and typed outgoing references only. Permit
// an explicit set of physical/operating scalar fields to change without
// rebuilding the full network. Canonical byte comparison guarantees that any
// other field (including newly added Model fields) triggers full validation.
// In particular, link endpoints, curves, patterns and quality-source links
// must remain exactly as they were in the previously validated model.
bool physicalOnlyChange(const HydraulicEntity& proposed, const ModelRecord& old,
                        const QUuid& uuid) {
    if (const HydraulicNodeReservoir* changed = std::get_if<HydraulicNodeReservoir>(&proposed)) {
        if (old.kind != 202) return false;
        const std::optional<HydraulicNodeReservoir> prior = ModelCodec<HydraulicNodeReservoir>::decode(
            qByteArrayFromBytes(old.payload));
        if (!prior || prior->uuid != uuid) return false;
        HydraulicNodeReservoir expected = *prior;
        expected.hydraulic_head_m = changed->hydraulic_head_m;
        expected.terrain_elevation_m = changed->terrain_elevation_m;
        expected.hydraulic_head_offset_m = changed->hydraulic_head_offset_m;
        expected.initial_chemical_concentration_mg_per_l = changed->initial_chemical_concentration_mg_per_l;
        expected.initial_water_age_h = changed->initial_water_age_h;
        return ModelCodec<HydraulicNodeReservoir>::encode(expected) ==
               ModelCodec<HydraulicNodeReservoir>::encode(*changed);
    }
    if (const HydraulicNodeTank* changed = std::get_if<HydraulicNodeTank>(&proposed)) {
        if (old.kind != 203) return false;
        const std::optional<HydraulicNodeTank> prior = ModelCodec<HydraulicNodeTank>::decode(
            qByteArrayFromBytes(old.payload));
        if (!prior || prior->uuid != uuid) return false;
        HydraulicNodeTank expected = *prior;
        expected.bottom_elevation_m = changed->bottom_elevation_m;
        expected.terrain_elevation_m = changed->terrain_elevation_m;
        expected.bottom_offset_m = changed->bottom_offset_m;
        expected.water_level_initial_m = changed->water_level_initial_m;
        expected.water_level_minimum_m = changed->water_level_minimum_m;
        expected.water_level_maximum_m = changed->water_level_maximum_m;
        expected.diameter_m = changed->diameter_m;
        expected.cross_section_area_m2 = changed->cross_section_area_m2;
        expected.volume_at_maximum_level_m3 = changed->volume_at_maximum_level_m3;
        expected.minimum_volume_m3 = changed->minimum_volume_m3;
        expected.mixing_fraction = changed->mixing_fraction;
        return ModelCodec<HydraulicNodeTank>::encode(expected) ==
               ModelCodec<HydraulicNodeTank>::encode(*changed);
    }
    if (const HydraulicLinkPump* changed = std::get_if<HydraulicLinkPump>(&proposed)) {
        if (old.kind != 205) return false;
        const std::optional<HydraulicLinkPump> prior = ModelCodec<HydraulicLinkPump>::decode(
            qByteArrayFromBytes(old.payload));
        if (!prior || prior->uuid != uuid) return false;
        HydraulicLinkPump expected = *prior;
        expected.constant_power_kw = changed->constant_power_kw;
        expected.initial_speed_ratio = changed->initial_speed_ratio;
        expected.constant_efficiency_percent = changed->constant_efficiency_percent;
        expected.energy_price_per_kw_h = changed->energy_price_per_kw_h;
        return ModelCodec<HydraulicLinkPump>::encode(expected) ==
               ModelCodec<HydraulicLinkPump>::encode(*changed);
    }
    if (const HydraulicLinkValve* changed = std::get_if<HydraulicLinkValve>(&proposed)) {
        if (old.kind != 206) return false;
        const std::optional<HydraulicLinkValve> prior = ModelCodec<HydraulicLinkValve>::decode(
            qByteArrayFromBytes(old.payload));
        if (!prior || prior->uuid != uuid) return false;
        HydraulicLinkValve expected = *prior;
        expected.setting_pressure_head_m = changed->setting_pressure_head_m;
        expected.setting_flow_m3_per_h = changed->setting_flow_m3_per_h;
        expected.setting_loss_coefficient = changed->setting_loss_coefficient;
        expected.setting_position_percent = changed->setting_position_percent;
        expected.diameter_mm = changed->diameter_mm;
        expected.minor_loss_coefficient = changed->minor_loss_coefficient;
        return ModelCodec<HydraulicLinkValve>::encode(expected) ==
               ModelCodec<HydraulicLinkValve>::encode(*changed);
    }
    return false;
}

// Verify the stored outgoing-reference index against the canonical validator's
// extraction before reusing that index for a bounded physical edit.
std::vector<Key> physicalReferences(const HydraulicEntity& entity) {
    std::vector<Key> references;
    const auto append = [&references](const QUuid& id) {
        if (!id.isNull()) references.push_back(keyFromUuid(id));
    };
    if (const HydraulicNodeReservoir* item = std::get_if<HydraulicNodeReservoir>(&entity)) {
        append(item->head_pattern_uuid);
        append(item->quality_source.pattern_uuid);
    } else if (const HydraulicNodeTank* item = std::get_if<HydraulicNodeTank>(&entity)) {
        append(item->volume_curve_uuid);
        append(item->quality_source.pattern_uuid);
    } else if (const HydraulicLinkPump* item = std::get_if<HydraulicLinkPump>(&entity)) {
        append(item->node_uuid_from);
        append(item->node_uuid_to);
        append(item->head_curve_uuid);
        append(item->speed_pattern_uuid);
        append(item->efficiency_curve_uuid);
        append(item->price_pattern_uuid);
    } else if (const HydraulicLinkValve* item = std::get_if<HydraulicLinkValve>(&entity)) {
        append(item->node_uuid_from);
        append(item->node_uuid_to);
        append(item->head_loss_curve_uuid);
        append(item->characteristic_curve_uuid);
    }
    std::sort(references.begin(), references.end());
    references.erase(std::unique(references.begin(), references.end()), references.end());
    return references;
}

// Mirror the canonical validator's outgoing references for demand points and
// hydraulic controls. Only fields inspected by NetworkReferenceValidator are
// indexed: unrelated UUID-valued metadata is not a hydraulic reference.
std::vector<Key> dependentReferences(const HydraulicEntity& entity) {
    std::vector<Key> references;
    const auto append = [&references](const QUuid& id) {
        if (!id.isNull()) references.push_back(keyFromUuid(id));
    };
    if (const HydraulicDemandPoint* point = std::get_if<HydraulicDemandPoint>(&entity)) {
        for (const HydraulicDemand& demand : point->demands) append(demand.pattern_uuid);
        if (point->attachment.type == HydraulicDemandPointAttachmentType::Pipe) {
            append(point->attachment.pipe_uuid);
            if (point->attachment.pipe_allocation_mode ==
                HydraulicDemandPointPipeAllocationMode::AssignedJunction)
                append(point->attachment.pipe_assigned_junction_uuid);
        } else if (point->attachment.type == HydraulicDemandPointAttachmentType::Junction) {
            append(point->attachment.junction_uuid);
        }
    } else if (const HydraulicControlSimple* control = std::get_if<HydraulicControlSimple>(&entity)) {
        append(control->link_uuid);
        append(control->trigger_node_uuid);
    } else if (const HydraulicControlRule* rule = std::get_if<HydraulicControlRule>(&entity)) {
        for (const HydraulicControlRulePremise& premise : rule->premises) {
            if (premise.object == HydraulicControlRuleObject::Node ||
                premise.object == HydraulicControlRuleObject::Link)
                append(premise.object_uuid);
        }
        for (const HydraulicControlRuleAction& action : rule->actions_then) append(action.link_uuid);
        for (const HydraulicControlRuleAction& action : rule->actions_else) append(action.link_uuid);
    }
    std::sort(references.begin(), references.end());
    references.erase(std::unique(references.begin(), references.end()), references.end());
    return references;
}

// Preserve the exact canonical validator reference sets across indexed edits.
std::vector<Key> membershipReferences(const HydraulicEntity& entity) {
    if (std::holds_alternative<HydraulicNodeReservoir>(entity) ||
        std::holds_alternative<HydraulicNodeTank>(entity) ||
        std::holds_alternative<HydraulicLinkPump>(entity) ||
        std::holds_alternative<HydraulicLinkValve>(entity)) return physicalReferences(entity);
    if (std::holds_alternative<HydraulicDemandPoint>(entity) ||
        std::holds_alternative<HydraulicControlSimple>(entity) ||
        std::holds_alternative<HydraulicControlRule>(entity)) return dependentReferences(entity);
    return scalarReferences(entity);
}

// A rewire changes the set of outgoing references and therefore cannot use the
// scalar-only path. Only allow the same restricted pipe hydraulic properties
// plus its two endpoints; any other field change requires canonical validation.
bool pipeEndpointOnlyChange(const HydraulicLinkPipe& proposed,
                            const HydraulicLinkPipe& prior) {
    HydraulicLinkPipe expected = prior;
    expected.node_uuid_from = proposed.node_uuid_from;
    expected.node_uuid_to = proposed.node_uuid_to;
    expected.diameter_mm = proposed.diameter_mm;
    expected.length_calculated_m = proposed.length_calculated_m;
    expected.length_measured_m = proposed.length_measured_m;
    expected.roughness_hazen_williams = proposed.roughness_hazen_williams;
    expected.roughness_darcy_weisbach_mm = proposed.roughness_darcy_weisbach_mm;
    expected.roughness_chezy_manning = proposed.roughness_chezy_manning;
    expected.minor_loss_coefficient = proposed.minor_loss_coefficient;
    return ModelCodec<HydraulicLinkPipe>::encode(expected) ==
           ModelCodec<HydraulicLinkPipe>::encode(proposed);
}

struct ValidateMembershipEntity {
    template<typename T>
    aowis::dvmdb::ModelValidationReport operator()(const T& entity) const {
        return aowis::dvmdb::validateHydraulicEntityValues(entity);
    }
};

struct EncodeMembershipEntity {
    template<typename T>
    QByteArray operator()(const T& entity) const {
        return ModelCodec<T>::encode(entity);
    }
};

struct MembershipEntityUuid {
    template<typename T>
    QUuid operator()(const T& entity) const {
        return entity.uuid;
    }
};

template<typename RevisionType>
std::optional<RevisionType> tryIndexedMembershipEditsUsing(
    const std::function<std::optional<ModelRecord>(const Key&)>& readModel,
    const std::function<std::vector<Key>(const Key&)>& readReferrers,
    const std::function<std::optional<Key>(const Key&)>& findOwner,
    const std::function<RevisionType(std::vector<ModelChange>)>& commit,
    const QUuid& networkUuid, const std::vector<HydraulicEntityChange>& changes,
    HydraulicEditDiagnostics* diagnostics) {
    const Key networkKey = keyFromUuid(networkUuid);
    const std::optional<ModelRecord> networkRoot = readModel(networkKey);
    if (!networkRoot || networkRoot->kind != hydraulicDistributionNetworkKind) return std::nullopt;
    Manifest manifest = decodeManifest(qByteArrayFromBytes(networkRoot->payload));
    if (manifest.metadata.uuid != networkUuid) return std::nullopt;
    checkRoot(manifest, *networkRoot);

    static constexpr std::array<std::uint16_t, collectionCount> kinds = {
#define MEMBER_KIND(name, type, kind) static_cast<std::uint16_t>(kind),
        AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(MEMBER_KIND)
#undef MEMBER_KIND
    };
    std::set<Key> seen;
    std::map<Key, const HydraulicEntityChange*> insertions;
    struct Removal {
        Key owner;
        std::size_t collection;
    };
    std::map<Key, Removal> removals;
    for (const HydraulicEntityChange& change : changes) {
        if (change.uuid.isNull() || change.uuid == networkUuid ||
            !seen.insert(keyFromUuid(change.uuid)).second) return std::nullopt;
        const Key key = keyFromUuid(change.uuid);
        if (change.value) {
            if (change.value->valueless_by_exception() ||
                std::visit(MembershipEntityUuid{}, *change.value) != change.uuid)
                return std::nullopt;
            if (change.value->index() >= 8 &&
                !std::holds_alternative<HydraulicNodeReservoir>(*change.value) &&
                !std::holds_alternative<HydraulicNodeJunction>(*change.value) &&
                !std::holds_alternative<HydraulicNodeTank>(*change.value) &&
                !std::holds_alternative<HydraulicLinkPipe>(*change.value) &&
                !std::holds_alternative<HydraulicLinkPump>(*change.value) &&
                !std::holds_alternative<HydraulicLinkValve>(*change.value) &&
                !std::holds_alternative<HydraulicDemandPoint>(*change.value) &&
                !std::holds_alternative<HydraulicControlSimple>(*change.value) &&
                !std::holds_alternative<HydraulicControlRule>(*change.value)) return std::nullopt;
            if (readModel(key)) return std::nullopt;
            const aowis::dvmdb::ModelValidationReport values =
                std::visit(ValidateMembershipEntity{}, *change.value);
            if (!values.valid())
                throw StorageError(StorageErrorKind::InvalidInput,
                                   "invalid hydraulic membership insertion: " + values.summary().toStdString());
            insertions.emplace(key, &change);
        } else {
            const std::optional<ModelRecord> old = readModel(key);
            if (!old) return std::nullopt;
            std::size_t collection = 0;
            std::optional<HydraulicEntity> decoded;
            QString error;
            if (old->kind >= 208 && old->kind <= 215) {
                collection = old->kind - 208;
                if (!validCatalogueRecord(*old, change.uuid)) return std::nullopt;
            } else if (old->kind == 202 || old->kind == 203 ||
                       old->kind == 205 || old->kind == 206) {
                // Decode the previous record before trusting its outgoing
                // reference index. A corrupt index must never authorize a
                // deletion based on incomplete incoming dependencies.
                switch (old->kind) {
#define DECODE_PHYSICAL(type, expectedKind, ordinal) \
                    case expectedKind: { \
                        const std::optional<type> value = ModelCodec<type>::decode( \
                            qByteArrayFromBytes(old->payload), &error); \
                        if (!value || value->uuid != change.uuid) return std::nullopt; \
                        collection = static_cast<std::size_t>(ordinal); \
                        decoded = HydraulicEntity{*value}; \
                        break; \
                    }
                    DECODE_PHYSICAL(HydraulicNodeReservoir, 202, HydraulicEntityType::Reservoir)
                    DECODE_PHYSICAL(HydraulicNodeTank, 203, HydraulicEntityType::Tank)
                    DECODE_PHYSICAL(HydraulicLinkPump, 205, HydraulicEntityType::Pump)
                    DECODE_PHYSICAL(HydraulicLinkValve, 206, HydraulicEntityType::Valve)
#undef DECODE_PHYSICAL
                    default: return std::nullopt;
                }
            } else if (old->kind == junctionKind) {
                collection = static_cast<std::size_t>(HydraulicEntityType::Junction);
                const std::optional<HydraulicNodeJunction> value =
                    ModelCodec<HydraulicNodeJunction>::decode(qByteArrayFromBytes(old->payload), &error);
                if (!value || value->uuid != change.uuid) return std::nullopt;
                decoded = HydraulicEntity{*value};
            } else if (old->kind == pipeKind) {
                collection = static_cast<std::size_t>(HydraulicEntityType::Pipe);
                const std::optional<HydraulicLinkPipe> value =
                    ModelCodec<HydraulicLinkPipe>::decode(qByteArrayFromBytes(old->payload), &error);
                if (!value || value->uuid != change.uuid) return std::nullopt;
                decoded = HydraulicEntity{*value};
            } else if (old->kind == 207 || old->kind == 216 || old->kind == 217) {
                switch (old->kind) {
#define DECODE_DEPENDENT(type, expectedKind, ordinal) \
                    case expectedKind: { \
                        const std::optional<type> value = ModelCodec<type>::decode( \
                            qByteArrayFromBytes(old->payload), &error); \
                        if (!value || value->uuid != change.uuid) return std::nullopt; \
                        collection = static_cast<std::size_t>(ordinal); \
                        decoded = HydraulicEntity{*value}; \
                        break; \
                    }
                    DECODE_DEPENDENT(HydraulicDemandPoint, 207, HydraulicEntityType::DemandPoint)
                    DECODE_DEPENDENT(HydraulicControlSimple, 216, HydraulicEntityType::SimpleControl)
                    DECODE_DEPENDENT(HydraulicControlRule, 217, HydraulicEntityType::RuleControl)
#undef DECODE_DEPENDENT
                    default: return std::nullopt;
                }
            } else return std::nullopt;
            const std::optional<Key> owning = findOwner(key);
            if (!owning || !manifest.chunks[collection].contains(uuidFromKey(*owning)) ||
                (decoded && old->references != membershipReferences(*decoded))) return std::nullopt;
            removals.emplace(key, Removal{*owning, collection});
        }
    }

    // Metadata references do not use persisted outgoing entity references.
    // Extract them with the SAME canonical reference walker as full validation;
    // this includes report selections and embedded multi-species relationships.
    QSet<QUuid> metadataReferences;
    if (!removals.empty()) {
        for (const aowis::dvmdb::HydraulicReference& reference :
             aowis::dvmdb::hydraulicDistributionReferences(manifest.metadata)) {
            if (reference.source_uuid == networkUuid && !reference.target_uuid.isNull())
                metadataReferences.insert(reference.target_uuid);
        }
    }
    for (const std::pair<const Key, Removal>& removal : removals) {
        if (metadataReferences.contains(uuidFromKey(removal.first))) return std::nullopt;
        const std::vector<Key> incoming = readReferrers(removal.first);
        if (std::find(incoming.begin(), incoming.end(), removal.second.owner) == incoming.end())
            return std::nullopt;
        for (const Key& referring : incoming) {
            if (referring != removal.second.owner && !removals.contains(referring))
                return std::nullopt;
        }
    }

    // Every inserted reference is validated against the exact accepted kinds,
    // regardless of whether the target already exists or is another insertion
    // in this same atomic batch. A reference into this batch's removals is
    // always illegal. Null references are allowed by the canonical validator.
    const std::function<bool(const QUuid&, std::initializer_list<std::uint16_t>)> validTarget =
        [&](const QUuid& id, std::initializer_list<std::uint16_t> accepted) -> bool {
        if (id.isNull()) return true;
        const Key key = keyFromUuid(id);
        if (removals.contains(key)) return false;
        const std::map<Key, const HydraulicEntityChange*>::const_iterator added = insertions.find(key);
        if (added != insertions.end()) {
            const std::size_t index = added->second->value->index();
            return std::find(accepted.begin(), accepted.end(), kinds[index]) != accepted.end();
        }
        const std::optional<ModelRecord> target = readModel(key);
        if (!target || std::find(accepted.begin(), accepted.end(), target->kind) == accepted.end())
            return false;
        return findOwner(key).has_value();
    };
    const std::function<bool(const QUuid&)> nodeTarget = [&](const QUuid& id) {
        return validTarget(id, {junctionKind, 202, 203});
    };
    const std::function<bool(const QUuid&)> patternTarget = [&](const QUuid& id) {
        return validTarget(id, {209});
    };
    for (const std::pair<const Key, const HydraulicEntityChange*>& entry : insertions) {
        const HydraulicEntityChange& change = *entry.second;
        if (const HydraulicNodeJunction* node = std::get_if<HydraulicNodeJunction>(&*change.value)) {
            for (const HydraulicDemand& demand : node->demands)
                if (!patternTarget(demand.pattern_uuid)) return std::nullopt;
            if (!patternTarget(node->quality_source.pattern_uuid)) return std::nullopt;
        } else if (const HydraulicNodeReservoir* reservoir =
                   std::get_if<HydraulicNodeReservoir>(&*change.value)) {
            if (!patternTarget(reservoir->head_pattern_uuid) ||
                !patternTarget(reservoir->quality_source.pattern_uuid)) return std::nullopt;
        } else if (const HydraulicNodeTank* tank = std::get_if<HydraulicNodeTank>(&*change.value)) {
            if (!validTarget(tank->volume_curve_uuid, {210}) ||
                !patternTarget(tank->quality_source.pattern_uuid)) return std::nullopt;
        } else if (const HydraulicLinkPipe* pipe = std::get_if<HydraulicLinkPipe>(&*change.value)) {
            if (!nodeTarget(pipe->node_uuid_from) || !nodeTarget(pipe->node_uuid_to) ||
                !validTarget(pipe->material_uuid, {208})) return std::nullopt;
        } else if (const HydraulicLinkPump* pump = std::get_if<HydraulicLinkPump>(&*change.value)) {
            if (!nodeTarget(pump->node_uuid_from) || !nodeTarget(pump->node_uuid_to) ||
                !validTarget(pump->head_curve_uuid, {211}) ||
                !patternTarget(pump->speed_pattern_uuid) ||
                !validTarget(pump->efficiency_curve_uuid, {212}) ||
                !patternTarget(pump->price_pattern_uuid)) return std::nullopt;
        } else if (const HydraulicLinkValve* valve = std::get_if<HydraulicLinkValve>(&*change.value)) {
            if (!nodeTarget(valve->node_uuid_from) || !nodeTarget(valve->node_uuid_to) ||
                !validTarget(valve->head_loss_curve_uuid, {213}) ||
                !validTarget(valve->characteristic_curve_uuid, {214})) return std::nullopt;
        } else if (const HydraulicDemandPoint* point = std::get_if<HydraulicDemandPoint>(&*change.value)) {
            for (const HydraulicDemand& demand : point->demands)
                if (!patternTarget(demand.pattern_uuid)) return std::nullopt;
            if (point->attachment.type == HydraulicDemandPointAttachmentType::Pipe) {
                if (!validTarget(point->attachment.pipe_uuid, {pipeKind}) ||
                    !std::isfinite(point->attachment.pipe_position) ||
                    point->attachment.pipe_position < 0.0 || point->attachment.pipe_position > 1.0)
                    return std::nullopt;
                if (point->attachment.pipe_allocation_mode ==
                    HydraulicDemandPointPipeAllocationMode::AssignedJunction) {
                    const QUuid assigned = point->attachment.pipe_assigned_junction_uuid;
                    if (!validTarget(assigned, {junctionKind})) return std::nullopt;
                    // The canonical validator also requires an assigned
                    // junction to be a real endpoint of the attached pipe.
                    // Check both existing and same-batch inserted pipes.
                    if (!point->attachment.pipe_uuid.isNull() && !assigned.isNull()) {
                        const Key pipeKey = keyFromUuid(point->attachment.pipe_uuid);
                        const std::map<Key, const HydraulicEntityChange*>::const_iterator inserted =
                            insertions.find(pipeKey);
                        std::optional<HydraulicLinkPipe> existingPipe;
                        const HydraulicLinkPipe* pipe = nullptr;
                        if (inserted != insertions.end()) {
                            pipe = std::get_if<HydraulicLinkPipe>(&*inserted->second->value);
                        } else {
                            const std::optional<ModelRecord> record = readModel(pipeKey);
                            if (!record || record->kind != pipeKind) return std::nullopt;
                            existingPipe = ModelCodec<HydraulicLinkPipe>::decode(
                                qByteArrayFromBytes(record->payload));
                            if (!existingPipe || existingPipe->uuid != point->attachment.pipe_uuid ||
                                record->references != scalarReferences(HydraulicEntity{*existingPipe}))
                                return std::nullopt;
                            pipe = &*existingPipe;
                        }
                        if (!pipe || (pipe->node_uuid_from != assigned &&
                                      pipe->node_uuid_to != assigned)) return std::nullopt;
                    }
                }
            } else if (point->attachment.type == HydraulicDemandPointAttachmentType::Junction) {
                if (!validTarget(point->attachment.junction_uuid, {junctionKind})) return std::nullopt;
            } else if (point->attachment.type != HydraulicDemandPointAttachmentType::None) {
                return std::nullopt;
            }
        } else if (const HydraulicControlSimple* control =
                   std::get_if<HydraulicControlSimple>(&*change.value)) {
            if (!validTarget(control->link_uuid, {pipeKind, 205, 206}) ||
                !nodeTarget(control->trigger_node_uuid)) return std::nullopt;
        } else if (const HydraulicControlRule* rule =
                   std::get_if<HydraulicControlRule>(&*change.value)) {
            for (const HydraulicControlRulePremise& premise : rule->premises) {
                if (premise.object == HydraulicControlRuleObject::Node &&
                    !nodeTarget(premise.object_uuid)) return std::nullopt;
                if (premise.object == HydraulicControlRuleObject::Link &&
                    !validTarget(premise.object_uuid, {pipeKind, 205, 206})) return std::nullopt;
            }
            for (const HydraulicControlRuleAction& action : rule->actions_then)
                if (!validTarget(action.link_uuid, {pipeKind, 205, 206})) return std::nullopt;
            for (const HydraulicControlRuleAction& action : rule->actions_else)
                if (!validTarget(action.link_uuid, {pipeKind, 205, 206})) return std::nullopt;
        } else if (change.value->index() >= 8) return std::nullopt;
        // Catalogue entries have no outgoing refs.
    }

    std::map<Key, std::optional<MemberChunk>> modifiedChunks;
    const std::function<MemberChunk&(const Key&, std::size_t)> mutableChunk =
        [&](const Key& key, std::size_t collection) -> MemberChunk& {
        std::map<Key, std::optional<MemberChunk>>::iterator found = modifiedChunks.find(key);
        if (found == modifiedChunks.end()) {
            const std::optional<ModelRecord> record = readModel(key);
            if (!record) throw StorageError(StorageErrorKind::Corruption, "missing chunk while editing membership");
            found = modifiedChunks.emplace(key, decodeChunk(*record, networkUuid, collection)).first;
        }
        if (!found->second) throw StorageError(StorageErrorKind::Internal, "membership chunk removed twice");
        return *found->second;
    };

    std::vector<ModelChange> pending;
    pending.reserve(changes.size() + 24);
    for (const HydraulicEntityChange& change : changes) {
        const Key key = keyFromUuid(change.uuid);
        if (change.value) {
            const std::size_t collection = change.value->index();
            QList<QUuid>& ids = manifest.chunks[collection];
            if (ids.isEmpty() || mutableChunk(keyFromUuid(ids.last()), collection).members.size() >= chunkCapacity) {
                if (manifest.nextChunk[collection] == std::numeric_limits<quint32>::max())
                    throw StorageError(StorageErrorKind::LimitExceeded, "hydraulic chunk serial exhausted");
                const QUuid id = chunkUuid(networkUuid, collection, manifest.nextChunk[collection]++);
                if (readModel(keyFromUuid(id)) || modifiedChunks.contains(keyFromUuid(id)))
                    throw StorageError(StorageErrorKind::Internal, "hydraulic membership chunk ID collision");
                ids.append(id);
                modifiedChunks.emplace(keyFromUuid(id), MemberChunk{networkUuid, collection, {}});
            }
            mutableChunk(keyFromUuid(ids.last()), collection).members.append(change.uuid);
            ModelRecord record;
            record.kind = kinds[collection];
            record.payload = bytesFromQByteArray(
                std::visit(EncodeMembershipEntity{}, *change.value));
            if (record.payload.empty()) throw StorageError(StorageErrorKind::Internal, "cannot encode inserted entity");
            record.references = membershipReferences(*change.value);
            pending.push_back(ModelChange{key, std::move(record)});
        } else {
            const Removal& removal = removals.at(key);
            const std::size_t collection = removal.collection;
            const Key owner = removal.owner;
            MemberChunk& chunk = mutableChunk(owner, collection);
            if (chunk.members.removeAll(change.uuid) != 1)
                throw StorageError(StorageErrorKind::Corruption, "member missing from declared membership chunk");
            if (chunk.members.isEmpty()) {
                modifiedChunks[owner] = std::nullopt;
                if (!manifest.chunks[collection].removeOne(uuidFromKey(owner)))
                    throw StorageError(StorageErrorKind::Corruption, "membership chunk not declared by manifest");
            }
            pending.push_back(ModelChange{key, std::nullopt});
        }
    }
    for (const std::pair<const Key, std::optional<MemberChunk>>& entry : modifiedChunks) {
        if (entry.second) pending.push_back(ModelChange{entry.first, encodeChunk(*entry.second)});
        else pending.push_back(ModelChange{entry.first, std::nullopt});
    }
    const Bytes encodedManifest = bytesFromQByteArray(encodeManifest(manifest));
    if (networkRoot->payload != encodedManifest || networkRoot->references != chunkKeys(manifest)) {
        ModelRecord root = *networkRoot;
        root.payload = encodedManifest;
        root.references = chunkKeys(manifest);
        pending.push_back(ModelChange{networkKey, std::move(root)});
    }
    const RevisionType result = commit(std::move(pending));
    if (diagnostics) {
        diagnostics->indexedMembershipFastPath = true;
        diagnostics->validatedEntities = changes.size();
    }
    return result;
}

// All reads and reverse-reference lookups belong to the same immutable UUIDv7
// revision. commitModel atomically verifies the expected HEAD and publishes
// root, chunks and entity records as a single revision or publishes nothing.
std::optional<RevisionId> tryIndexedUuidMembershipEdits(
    Repository& repository, const ProjectId& project, std::string_view branch,
    const QUuid& networkUuid, const std::vector<HydraulicEntityChange>& changes,
    const RevisionId& expectedHead, const CommitMetadata& metadata,
    HydraulicEditDiagnostics* diagnostics) {
    return tryIndexedMembershipEditsUsing<RevisionId>(
        [&repository, &project, &expectedHead](const Key& key) {
            return repository.getModelAtRevision(project, expectedHead, key);
        },
        [&repository, &project, &expectedHead](const Key& key) {
            return repository.referencingModelAtRevision(project, expectedHead, key);
        },
        [&repository, &project, &expectedHead, &networkUuid](const Key& key) {
            return ownerChunkAtRevision(repository, project, expectedHead, networkUuid, key);
        },
        [&repository, &project, branch, &expectedHead, &metadata](std::vector<ModelChange> pending) {
            return repository.commitModel(project, branch, std::move(pending), metadata, expectedHead,
                false, std::nullopt, annotations::validateAnnotationSnapshot);
        }, networkUuid, changes, diagnostics);
}

// Encode and validate single canonical entities for the revision-pinned
// indexed write paths. Ineligible batches fall back to full validation.
struct EncodeIndexedEntity {
    template<typename T>
    QByteArray operator()(const T& entity) const {
        return ModelCodec<T>::encode(entity);
    }
};

struct ValidateIndexedEntity {
    template<typename T>
    aowis::dvmdb::ModelValidationReport operator()(const T& entity) const {
        return aowis::dvmdb::validateHydraulicEntityValues(entity);
    }
};

struct IndexedEntityUuid {
    template<typename T>
    QUuid operator()(const T& entity) const {
        return entity.uuid;
    }
};

// These edits do not change collection membership or any outgoing reference.
// Every record and membership ownership proof is read at expectedHead; the
// atomic model commit rechecks that exact HEAD before publishing.
std::optional<RevisionId> tryIndexedUuidPhysicalEdits(
    Repository& repository, const ProjectId& project, std::string_view branch,
    const QUuid& networkUuid, const std::vector<HydraulicEntityChange>& changes,
    const RevisionId& expectedHead, const CommitMetadata& metadata,
    HydraulicEditDiagnostics* diagnostics) {
    std::set<Key> seen;
    std::vector<ModelChange> pending;
    pending.reserve(changes.size());
    for (const HydraulicEntityChange& change : changes) {
        if (change.uuid.isNull() || change.uuid == networkUuid || !change.value ||
            change.value->valueless_by_exception() ||
            std::visit(IndexedEntityUuid{}, *change.value) != change.uuid)
            return std::nullopt;
        const Key key = keyFromUuid(change.uuid);
        if (!seen.insert(key).second ||
            !ownerChunkAtRevision(repository, project, expectedHead, networkUuid, key))
            return std::nullopt;
        const std::optional<ModelRecord> old =
            repository.getModelAtRevision(project, expectedHead, key);
        if (!old || !physicalOnlyChange(*change.value, *old, change.uuid) ||
            old->references != physicalReferences(*change.value))
            return std::nullopt;
        const aowis::dvmdb::ModelValidationReport values =
            std::visit(ValidateIndexedEntity{}, *change.value);
        if (!values.valid())
            throw StorageError(StorageErrorKind::InvalidInput,
                               "invalid hydraulic physical edit: " + values.summary().toStdString());
        ModelRecord updated = *old;
        updated.payload = bytesFromQByteArray(std::visit(EncodeIndexedEntity{}, *change.value));
        if (updated.payload.empty()) return std::nullopt;
        if (updated.payload != old->payload)
            pending.push_back(ModelChange{key, std::move(updated)});
    }
    RevisionId result = expectedHead;
    if (pending.empty()) {
        if (repository.head(project, branch) != expectedHead)
            throw StorageError(StorageErrorKind::Conflict,
                               "branch head changed during UUIDv7 hydraulic physical edit");
    } else {
        result = repository.commitModel(project, branch, std::move(pending), metadata, expectedHead,
                false, std::nullopt, annotations::validateAnnotationSnapshot);
    }
    if (diagnostics) {
        diagnostics->indexedPhysicalFastPath = true;
        diagnostics->validatedEntities = changes.size();
    }
    return result;
}

// Catalogues have no outgoing references. Their payloads may be replaced
// without decoding the aggregate, provided the stored kind and canonical
// identity are unchanged and the current revision proves network ownership.
std::optional<RevisionId> tryIndexedUuidCatalogueEdits(
    Repository& repository, const ProjectId& project, std::string_view branch,
    const QUuid& networkUuid, const std::vector<HydraulicEntityChange>& changes,
    const RevisionId& expectedHead, const CommitMetadata& metadata,
    HydraulicEditDiagnostics* diagnostics) {
    std::set<Key> seen;
    std::vector<ModelChange> pending;
    pending.reserve(changes.size());
    for (const HydraulicEntityChange& change : changes) {
        if (change.uuid.isNull() || change.uuid == networkUuid || !change.value ||
            change.value->valueless_by_exception() || change.value->index() >= 8 ||
            std::visit(IndexedEntityUuid{}, *change.value) != change.uuid)
            return std::nullopt;
        const Key key = keyFromUuid(change.uuid);
        if (!seen.insert(key).second ||
            !ownerChunkAtRevision(repository, project, expectedHead, networkUuid, key))
            return std::nullopt;
        const std::optional<ModelRecord> old =
            repository.getModelAtRevision(project, expectedHead, key);
        if (!old || old->kind != 208 + change.value->index() ||
            !validCatalogueRecord(*old, change.uuid))
            return std::nullopt;
        const aowis::dvmdb::ModelValidationReport values =
            std::visit(ValidateIndexedEntity{}, *change.value);
        if (!values.valid())
            throw StorageError(StorageErrorKind::InvalidInput,
                               "invalid hydraulic catalogue edit: " + values.summary().toStdString());
        ModelRecord updated = *old;
        updated.payload = bytesFromQByteArray(std::visit(EncodeIndexedEntity{}, *change.value));
        if (updated.payload.empty()) return std::nullopt;
        if (updated.payload != old->payload)
            pending.push_back(ModelChange{key, std::move(updated)});
    }
    RevisionId result = expectedHead;
    if (pending.empty()) {
        if (repository.head(project, branch) != expectedHead)
            throw StorageError(StorageErrorKind::Conflict,
                               "branch head changed during UUIDv7 hydraulic catalogue edit");
    } else {
        result = repository.commitModel(project, branch, std::move(pending), metadata, expectedHead,
                false, std::nullopt, annotations::validateAnnotationSnapshot);
    }
    if (diagnostics) {
        diagnostics->indexedCatalogueFastPath = true;
        diagnostics->validatedEntities = changes.size();
    }
    return result;
}

// An existing pipe may change endpoints without decoding every member of a
// large network, but only when its membership chunk is the sole incoming
// reference. A dependent demand point or control forces complete validation.
// Every lookup is pinned to the same immutable UUIDv7 revision.
std::optional<RevisionId> tryIndexedUuidPipeRewires(
    Repository& repository, const ProjectId& project, std::string_view branch,
    const QUuid& networkUuid, const std::vector<HydraulicEntityChange>& changes,
    const RevisionId& expectedHead, const CommitMetadata& metadata,
    HydraulicEditDiagnostics* diagnostics) {
    std::set<Key> seen;
    std::vector<ModelChange> pending;
    pending.reserve(changes.size());
    const std::function<bool(const QUuid&, bool)> validTarget = [&](const QUuid& target, bool material) -> bool {
        if (target.isNull()) return true;
        const Key key = keyFromUuid(target);
        const std::optional<ModelRecord> record =
            repository.getModelAtRevision(project, expectedHead, key);
        if (!record) return false;
        if (material) {
            if (record->kind != 208) return false;
        } else if (record->kind != junctionKind && record->kind != 202 && record->kind != 203) {
            return false;
        }
        return ownerChunkAtRevision(repository, project, expectedHead, networkUuid, key).has_value();
    };
    for (const HydraulicEntityChange& change : changes) {
        if (change.uuid.isNull() || change.uuid == networkUuid || !change.value ||
            change.value->valueless_by_exception()) return std::nullopt;
        const HydraulicLinkPipe* proposed = std::get_if<HydraulicLinkPipe>(&*change.value);
        if (!proposed || proposed->uuid != change.uuid) return std::nullopt;
        const Key key = keyFromUuid(change.uuid);
        if (!seen.insert(key).second) return std::nullopt;
        const std::optional<Key> owning =
            ownerChunkAtRevision(repository, project, expectedHead, networkUuid, key);
        if (!owning) return std::nullopt;
        const std::vector<Key> incoming =
            repository.referencingModelAtRevision(project, expectedHead, key);
        if (incoming.size() != 1 || incoming.front() != *owning) return std::nullopt;
        const std::optional<ModelRecord> old =
            repository.getModelAtRevision(project, expectedHead, key);
        if (!old || old->kind != pipeKind) return std::nullopt;
        const std::optional<HydraulicLinkPipe> prior =
            ModelCodec<HydraulicLinkPipe>::decode(qByteArrayFromBytes(old->payload));
        if (!prior || prior->uuid != change.uuid ||
            !pipeEndpointOnlyChange(*proposed, *prior) ||
            old->references != scalarReferences(HydraulicEntity{*prior})) return std::nullopt;
        if (!validTarget(proposed->node_uuid_from, false) ||
            !validTarget(proposed->node_uuid_to, false) ||
            !validTarget(proposed->material_uuid, true)) return std::nullopt;
        const aowis::dvmdb::ModelValidationReport values =
            aowis::dvmdb::validateHydraulicEntityValues(*proposed);
        if (!values.valid())
            throw StorageError(StorageErrorKind::InvalidInput,
                               "invalid hydraulic topology edit: " + values.summary().toStdString());
        ModelRecord updated = *old;
        updated.payload = bytesFromQByteArray(ModelCodec<HydraulicLinkPipe>::encode(*proposed));
        if (updated.payload.empty()) return std::nullopt;
        updated.references = scalarReferences(HydraulicEntity{*proposed});
        if (updated.payload != old->payload || updated.references != old->references)
            pending.push_back(ModelChange{key, std::move(updated)});
    }
    RevisionId result = expectedHead;
    if (pending.empty()) {
        if (repository.head(project, branch) != expectedHead)
            throw StorageError(StorageErrorKind::Conflict,
                               "branch head changed during UUIDv7 hydraulic topology edit");
    } else {
        result = repository.commitModel(project, branch, std::move(pending), metadata, expectedHead,
                false, std::nullopt, annotations::validateAnnotationSnapshot);
    }
    if (diagnostics) {
        diagnostics->indexedTopologyFastPath = true;
        diagnostics->validatedEntities = changes.size();
    }
    return result;
}

// Reference-changing edits for existing demand points and controls use typed
// target reads pinned to expectedHead. The previous persisted reference index
// must exactly match the decoded old entity before it can be updated. Mixed
// changes and new entities are handled by the full-network validator.
std::optional<RevisionId> tryIndexedUuidDependentUpdates(
    Repository& repository, const ProjectId& project, std::string_view branch,
    const QUuid& networkUuid, const std::vector<HydraulicEntityChange>& changes,
    const RevisionId& expectedHead, const CommitMetadata& metadata,
    HydraulicEditDiagnostics* diagnostics) {
    std::set<Key> seen;
    std::vector<ModelChange> pending;
    pending.reserve(changes.size());
    const std::function<bool(const QUuid&, std::initializer_list<std::uint16_t>)> validTarget =
        [&](const QUuid& id, std::initializer_list<std::uint16_t> accepted) -> bool {
        if (id.isNull()) return true;
        const Key key = keyFromUuid(id);
        const std::optional<ModelRecord> target =
            repository.getModelAtRevision(project, expectedHead, key);
        if (!target || std::find(accepted.begin(), accepted.end(), target->kind) == accepted.end())
            return false;
        return ownerChunkAtRevision(repository, project, expectedHead, networkUuid, key).has_value();
    };
    const std::function<bool(const QUuid&)> nodeTarget = [&](const QUuid& id) -> bool {
        return validTarget(id, {junctionKind, 202, 203});
    };
    for (const HydraulicEntityChange& change : changes) {
        if (change.uuid.isNull() || change.uuid == networkUuid || !change.value ||
            change.value->valueless_by_exception() ||
            (!std::holds_alternative<HydraulicDemandPoint>(*change.value) &&
             !std::holds_alternative<HydraulicControlSimple>(*change.value) &&
             !std::holds_alternative<HydraulicControlRule>(*change.value)) ||
            std::visit(IndexedEntityUuid{}, *change.value) != change.uuid)
            return std::nullopt;
        const Key key = keyFromUuid(change.uuid);
        if (!seen.insert(key).second ||
            !ownerChunkAtRevision(repository, project, expectedHead, networkUuid, key))
            return std::nullopt;
        const std::optional<ModelRecord> old =
            repository.getModelAtRevision(project, expectedHead, key);
        if (!old) return std::nullopt;
        std::optional<HydraulicEntity> previous;
        const QByteArray oldBytes = qByteArrayFromBytes(old->payload);
        if (std::holds_alternative<HydraulicDemandPoint>(*change.value) && old->kind == 207) {
            const std::optional<HydraulicDemandPoint> decoded = ModelCodec<HydraulicDemandPoint>::decode(oldBytes);
            if (decoded && decoded->uuid == change.uuid) previous = HydraulicEntity{*decoded};
        } else if (std::holds_alternative<HydraulicControlSimple>(*change.value) && old->kind == 216) {
            const std::optional<HydraulicControlSimple> decoded = ModelCodec<HydraulicControlSimple>::decode(oldBytes);
            if (decoded && decoded->uuid == change.uuid) previous = HydraulicEntity{*decoded};
        } else if (std::holds_alternative<HydraulicControlRule>(*change.value) && old->kind == 217) {
            const std::optional<HydraulicControlRule> decoded = ModelCodec<HydraulicControlRule>::decode(oldBytes);
            if (decoded && decoded->uuid == change.uuid) previous = HydraulicEntity{*decoded};
        }
        if (!previous || old->references != dependentReferences(*previous)) return std::nullopt;
        if (const HydraulicDemandPoint* point = std::get_if<HydraulicDemandPoint>(&*change.value)) {
            for (const HydraulicDemand& demand : point->demands)
                if (!validTarget(demand.pattern_uuid, {209})) return std::nullopt;
            if (point->attachment.type == HydraulicDemandPointAttachmentType::Pipe) {
                const QUuid pipeUuid = point->attachment.pipe_uuid;
                if (!validTarget(pipeUuid, {pipeKind}) ||
                    !std::isfinite(point->attachment.pipe_position) ||
                    point->attachment.pipe_position < 0.0 || point->attachment.pipe_position > 1.0)
                    return std::nullopt;
                if (point->attachment.pipe_allocation_mode ==
                    HydraulicDemandPointPipeAllocationMode::AssignedJunction) {
                    const QUuid junctionUuid = point->attachment.pipe_assigned_junction_uuid;
                    if (!validTarget(junctionUuid, {junctionKind})) return std::nullopt;
                    if (!pipeUuid.isNull() && !junctionUuid.isNull()) {
                        const std::optional<ModelRecord> pipeRecord = repository.getModelAtRevision(
                            project, expectedHead, keyFromUuid(pipeUuid));
                        if (!pipeRecord || pipeRecord->kind != pipeKind) return std::nullopt;
                        const std::optional<HydraulicLinkPipe> pipe = ModelCodec<HydraulicLinkPipe>::decode(
                            qByteArrayFromBytes(pipeRecord->payload));
                        if (!pipe || pipe->uuid != pipeUuid ||
                            pipeRecord->references != scalarReferences(HydraulicEntity{*pipe}) ||
                            (pipe->node_uuid_from != junctionUuid && pipe->node_uuid_to != junctionUuid))
                            return std::nullopt;
                    }
                }
            } else if (point->attachment.type == HydraulicDemandPointAttachmentType::Junction) {
                if (!validTarget(point->attachment.junction_uuid, {junctionKind})) return std::nullopt;
            } else if (point->attachment.type != HydraulicDemandPointAttachmentType::None) {
                return std::nullopt;
            }
        } else if (const HydraulicControlSimple* control =
                   std::get_if<HydraulicControlSimple>(&*change.value)) {
            if (!validTarget(control->link_uuid, {pipeKind, 205, 206}) ||
                !nodeTarget(control->trigger_node_uuid)) return std::nullopt;
        } else if (const HydraulicControlRule* rule =
                   std::get_if<HydraulicControlRule>(&*change.value)) {
            for (const HydraulicControlRulePremise& premise : rule->premises) {
                if (premise.object == HydraulicControlRuleObject::Node &&
                    !nodeTarget(premise.object_uuid)) return std::nullopt;
                if (premise.object == HydraulicControlRuleObject::Link &&
                    !validTarget(premise.object_uuid, {pipeKind, 205, 206})) return std::nullopt;
            }
            for (const HydraulicControlRuleAction& action : rule->actions_then)
                if (!validTarget(action.link_uuid, {pipeKind, 205, 206})) return std::nullopt;
            for (const HydraulicControlRuleAction& action : rule->actions_else)
                if (!validTarget(action.link_uuid, {pipeKind, 205, 206})) return std::nullopt;
        }
        const aowis::dvmdb::ModelValidationReport values =
            std::visit(ValidateIndexedEntity{}, *change.value);
        if (!values.valid())
            throw StorageError(StorageErrorKind::InvalidInput,
                               "invalid hydraulic dependent edit: " + values.summary().toStdString());
        ModelRecord updated = *old;
        updated.payload = bytesFromQByteArray(std::visit(EncodeIndexedEntity{}, *change.value));
        if (updated.payload.empty()) return std::nullopt;
        updated.references = dependentReferences(*change.value);
        if (updated.payload != old->payload || updated.references != old->references)
            pending.push_back(ModelChange{key, std::move(updated)});
    }
    RevisionId result = expectedHead;
    if (pending.empty()) {
        if (repository.head(project, branch) != expectedHead)
            throw StorageError(StorageErrorKind::Conflict,
                               "branch head changed during UUIDv7 hydraulic dependent edit");
    } else {
        result = repository.commitModel(project, branch, std::move(pending), metadata, expectedHead,
                false, std::nullopt, annotations::validateAnnotationSnapshot);
    }
    if (diagnostics) {
        diagnostics->indexedDependentUpdateFastPath = true;
        diagnostics->validatedEntities = changes.size();
    }
    return result;
}

// UUIDv7 indexed scalar-edit counterpart. All ownership and payload reads are
// pinned to one immutable project revision; commitModel() atomically checks
// the same expected HEAD before publishing. An ineligible batch returns
// nullopt WITHOUT applying any of its changes, so the caller can use the
// complete-network validator instead.
std::optional<RevisionId> tryIndexedUuidScalarEdits(
    Repository& repository, const ProjectId& project, std::string_view branch,
    const QUuid& networkUuid, const std::vector<HydraulicEntityChange>& changes,
    const RevisionId& expectedHead, const CommitMetadata& metadata,
    HydraulicEditDiagnostics* diagnostics) {
    std::set<Key> seen;
    std::vector<ModelChange> pending;
    pending.reserve(changes.size());
    for (const HydraulicEntityChange& change : changes) {
        if (!change.value || change.value->valueless_by_exception() ||
            change.uuid.isNull() || change.uuid == networkUuid) return std::nullopt;
        const Key key = keyFromUuid(change.uuid);
        if (!seen.insert(key).second) return std::nullopt;
        // Only the two scalar-whitelisted entity types are eligible.
        // Use concrete types, never an unchecked variant alternative.
        const HydraulicLinkPipe* pipe = std::get_if<HydraulicLinkPipe>(&*change.value);
        const HydraulicNodeJunction* junction =
            std::get_if<HydraulicNodeJunction>(&*change.value);
        if ((!pipe || pipe->uuid != change.uuid) &&
            (!junction || junction->uuid != change.uuid)) return std::nullopt;
        if (!ownerChunkAtRevision(repository, project, expectedHead, networkUuid, key))
            return std::nullopt;
        const std::optional<ModelRecord> old =
            repository.getModelAtRevision(project, expectedHead, key);
        if (!old || !scalarOnlyChange(*change.value, *old, change.uuid))
            return std::nullopt;
        if (old->references != scalarReferences(*change.value)) return std::nullopt;
        aowis::dvmdb::ModelValidationReport values;
        ModelRecord updated = *old;
        if (pipe) {
            values = aowis::dvmdb::validateHydraulicEntityValues(*pipe);
            updated.payload = bytesFromQByteArray(ModelCodec<HydraulicLinkPipe>::encode(*pipe));
        } else if (junction) {
            values = aowis::dvmdb::validateHydraulicEntityValues(*junction);
            updated.payload = bytesFromQByteArray(ModelCodec<HydraulicNodeJunction>::encode(*junction));
        }
        if (!values.valid())
            throw StorageError(StorageErrorKind::InvalidInput,
                               "invalid hydraulic scalar edit: " + values.summary().toStdString());
        if (updated.payload.empty()) return std::nullopt;
        if (updated.payload != old->payload)
            pending.push_back(ModelChange{key, std::move(updated)});
    }
    RevisionId result = expectedHead;
    if (pending.empty()) {
        if (repository.head(project, branch) != expectedHead)
            throw StorageError(StorageErrorKind::Conflict,
                               "branch head changed during UUIDv7 hydraulic scalar edit");
    } else {
        result = repository.commitModel(project, branch, std::move(pending), metadata, expectedHead,
                false, std::nullopt, annotations::validateAnnotationSnapshot);
    }
    if (diagnostics) {
        diagnostics->indexedScalarFastPath = true;
        diagnostics->validatedEntities = changes.size();
    }
    return result;
}

} // namespace

std::uint16_t hydraulicMemberKindForCollection(std::size_t collection) {
    static constexpr std::array<std::uint16_t, collectionCount> kinds = {
#define MEMBER_KIND(name, type, kind) static_cast<std::uint16_t>(kind),
        AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(MEMBER_KIND)
#undef MEMBER_KIND
    };
    if (collection >= kinds.size())
        throw StorageError(StorageErrorKind::InvalidInput,
                           "unknown hydraulic membership collection");
    return kinds[collection];
}

CanonicalHydraulicMemberImage canonicalHydraulicMemberImage(
        const aowis::model::ModelEntityEdit& edit, const QByteArray& image) {
    if (edit.entityId.isNull() || edit.ownerLayerId || image.isEmpty())
        throw StorageError(StorageErrorKind::InvalidInput,
                           "invalid canonical hydraulic member identity or image");
    std::uint16_t collection = 0;
#define CANONICAL_HISTORY_MEMBER(name, type, memberKind) \
    if (edit.entityType == QStringLiteral(#type)) { \
        QString error; \
        const std::optional<type> decoded = ModelCodec<type>::decode(image, &error); \
        if (!decoded || decoded->uuid != edit.entityId || \
            ModelCodec<type>::encode(*decoded) != image) \
            throw StorageError(StorageErrorKind::InvalidInput, \
                               "noncanonical hydraulic member MODEL image"); \
        ModelRecord record; \
        record.kind = static_cast<std::uint16_t>(memberKind); \
        record.payload = bytesFromQByteArray(image); \
        record.references = membershipReferences(HydraulicEntity{*decoded}); \
        return CanonicalHydraulicMemberImage{collection, std::move(record)}; \
    } \
    ++collection;
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(CANONICAL_HISTORY_MEMBER)
#undef CANONICAL_HISTORY_MEMBER
    throw StorageError(StorageErrorKind::InvalidInput,
                       "unsupported hydraulic member MODEL entity type");
}

ModelChange materializeDraftRootEdit(
    const std::function<std::optional<ModelRecord>(const Key&)>& readCurrent,
    const aowis::model::ModelEntityEdit& edit)
{
    if (edit.entityType != QString::fromLatin1(aowis::model::hydraulicDistributionRootEditType) ||
        edit.entityId.isNull() || !edit.before || !edit.after)
        throw StorageError(StorageErrorKind::InvalidInput, "invalid network-root MODEL event");
    const Key rootKey = keyFromUuid(edit.entityId);
    const std::optional<ModelRecord> root = readCurrent(rootKey);
    if (!root || root->kind != hydraulicDistributionNetworkKind)
        throw StorageError(StorageErrorKind::InvalidInput, "network-root MODEL event has no manifest");
    Manifest manifest = decodeManifest(qByteArrayFromBytes(root->payload));
    checkRoot(manifest, *root);
    if (manifest.metadata.uuid != edit.entityId ||
        aowis::model::hydraulicDistributionRootImage(manifest.metadata) != *edit.before)
        throw StorageError(StorageErrorKind::Conflict, "stale network-root MODEL before-image");
    QString error;
    const std::optional<NetworkHydraulicDistribution> after =
        aowis::model::decodeHydraulicDistributionRootImage(*edit.after, &error);
    if (!after || after->uuid != manifest.metadata.uuid ||
        after->id.trimmed().isEmpty() || after->id.size() > 255)
        throw StorageError(StorageErrorKind::InvalidInput,
                           "invalid network-root MODEL after-image: " + error.toStdString());
    // Verify references and numeric rules against the entire saved network,
    // not only the scalar metadata projection.
    std::optional<NetworkHydraulicDistribution> complete =
        loadDraftHydraulicDistributionNetwork(readCurrent, edit.entityId);
    if (!complete || !aowis::model::applyHydraulicDistributionRootMetadata(*complete, *after))
        throw StorageError(StorageErrorKind::InvalidInput, "cannot update network-root metadata");
    const aowis::dvmdb::HydraulicDependencyValidation validation =
        aowis::dvmdb::validateHydraulicDistributionNetworkWithDependencies(*complete);
    if (!validation.report.valid())
        throw StorageError(StorageErrorKind::InvalidInput,
                           "invalid network-root metadata: " + validation.report.summary().toStdString());
    manifest.metadata = *after; // all 17 member lists remain in existing chunks
    ModelRecord changed = *root;
    changed.payload = bytesFromQByteArray(encodeManifest(manifest));
    return ModelChange{rootKey, std::move(changed)};
}

std::vector<ModelChange> fullDraftHydraulicDistributionNetworkChanges(const NetworkHydraulicDistribution& network) {
    if (network.uuid.isNull() || network.id.trimmed().isEmpty())
        throw StorageError(StorageErrorKind::InvalidInput, "invalid imported hydraulic distribution network identity or name");
    const aowis::dvmdb::HydraulicDependencyValidation validated =
        aowis::dvmdb::validateHydraulicDistributionNetworkWithDependencies(network);
    if (!validated.report.valid())
        throw StorageError(StorageErrorKind::InvalidInput,
                           "invalid imported hydraulic distribution network: " + validated.report.summary().toStdString());
    Manifest next = manifestFor(network);
    const std::set<Key> members = memberKeys(next);
    const DependencyIndex references = indexedDependencies(validated.dependencies, members);
    std::vector<ModelChange> changes;
    changes.reserve(members.size() + 1);
#define APPEND_IMPORTED_COLLECTION(name, type, kind) \
    addEntities(network.name, static_cast<std::uint16_t>(kind), references, changes);
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(APPEND_IMPORTED_COLLECTION)
#undef APPEND_IMPORTED_COLLECTION
    buildChunks(next, changes);
    ModelRecord root;
    root.kind = hydraulicDistributionNetworkKind;
    root.payload = bytesFromQByteArray(encodeManifest(next));
    root.references = chunkKeys(next);
    changes.push_back(ModelChange{keyFromUuid(network.uuid), std::move(root)});
    return changes;
}

ModelChange emptyDraftHydraulicDistributionNetworkRoot(const QUuid& networkId, const QString& name) {
    if (networkId.isNull() || name.trimmed().isEmpty() || name.size() > 255)
        throw StorageError(StorageErrorKind::InvalidInput, "invalid new hydraulic distribution network identity or name");
    NetworkHydraulicDistribution network;
    network.uuid = networkId;
    network.id = name;
    Manifest manifest = manifestFor(network);
    ModelRecord root;
    root.kind = hydraulicDistributionNetworkKind;
    root.payload = bytesFromQByteArray(encodeManifest(manifest));
    root.references = chunkKeys(manifest);
    return ModelChange{keyFromUuid(networkId), std::move(root)};
}

std::optional<NetworkHydraulicDistribution> loadDraftHydraulicDistributionNetwork(
    const std::function<std::optional<ModelRecord>(const Key&)>& readCurrent,
    const QUuid& networkId) {
    if (networkId.isNull())
        throw StorageError(StorageErrorKind::InvalidInput, "hydraulic distribution network UUID is null");
    const std::optional<ModelRecord> root = readCurrent(keyFromUuid(networkId));
    if (!root || root->kind != hydraulicDistributionNetworkKind) return std::nullopt;
    Manifest manifest = decodeManifest(qByteArrayFromBytes(root->payload));
    if (manifest.metadata.uuid != networkId)
        throw StorageError(StorageErrorKind::Corruption, "draft network root UUID mismatch");
    checkRoot(manifest, *root);
    loadMembersUsing(readCurrent, manifest);
    const std::set<Key> members = memberKeys(manifest);
    NetworkHydraulicDistribution network = std::move(manifest.metadata);
    DependencyIndex storedReferences;
    std::size_t ordinal = 0;
#define RESTORE_DRAFT(name, type, entityKind) \
    for (const QUuid& uuid : manifest.members[ordinal]) { \
        const std::optional<ModelRecord> record = readCurrent(keyFromUuid(uuid)); \
        if (!record || record->kind != static_cast<std::uint16_t>(entityKind)) \
            throw StorageError(StorageErrorKind::Corruption, "missing or wrong-type draft hydraulic entity"); \
        QString error; \
        const std::optional<type> entity = ModelCodec<type>::decode(qByteArrayFromBytes(record->payload), &error); \
        if (!entity || entity->uuid != uuid || \
            ModelCodec<type>::encode(*entity) != qByteArrayFromBytes(record->payload)) \
            throw StorageError(StorageErrorKind::Corruption, "invalid draft hydraulic entity: " + error.toStdString()); \
        for (const Key& target : record->references) \
            storedReferences.emplace_back(keyFromUuid(uuid), target); \
        network.name.append(*entity); \
    } \
    ++ordinal;
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(RESTORE_DRAFT)
#undef RESTORE_DRAFT
    const aowis::dvmdb::HydraulicDependencyValidation validated =
        aowis::dvmdb::validateHydraulicDistributionNetworkWithDependencies(network);
    if (!validated.report.valid())
        throw StorageError(StorageErrorKind::Corruption,
                           "draft hydraulic distribution network invalid: " + validated.report.summary().toStdString());
    const DependencyIndex canonicalReferences = indexedDependencies(validated.dependencies, members);
    std::sort(storedReferences.begin(), storedReferences.end());
    storedReferences.erase(std::unique(storedReferences.begin(), storedReferences.end()),
                           storedReferences.end());
    if (storedReferences != canonicalReferences)
        throw StorageError(StorageErrorKind::Corruption,
                           "draft hydraulic dependencies disagree with canonical model");
    return network;
}

namespace {

// Path prefix the reference and value validators use for one entity, in
// AOWIS_DVMDB_HYDRAULIC_COLLECTIONS order.
constexpr std::array<const char*, collectionCount> entityPathNames = {
    "pipe_material", "pattern_time", "curve_tank_volume", "curve_pump_head",
    "curve_pump_efficiency", "curve_valve_headloss", "curve_valve_characteristic",
    "curve_generic", "reservoir", "junction", "tank", "demand_point", "pipe",
    "pump", "valve", "control_simple", "control_rule"};

std::optional<std::size_t> collectionOfKind(std::uint16_t kind) {
    std::size_t ordinal = 0;
#define COLLECTION_OF_KIND(name, type, entityKind) \
    if (kind == static_cast<std::uint16_t>(entityKind)) return ordinal; \
    ++ordinal;
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(COLLECTION_OF_KIND)
#undef COLLECTION_OF_KIND
    return std::nullopt;
}

// Decodes a canonical member record into its collection of `network`.
void appendDecodedMember(NetworkHydraulicDistribution& network, const ModelRecord& record,
                         const QUuid& uuid) {
    std::size_t ordinal = 0;
#define APPEND_DECODED(name, type, entityKind) \
    if (record.kind == static_cast<std::uint16_t>(entityKind)) { \
        QString error; \
        const std::optional<type> entity = \
            ModelCodec<type>::decode(qByteArrayFromBytes(record.payload), &error); \
        if (!entity || entity->uuid != uuid || \
            ModelCodec<type>::encode(*entity) != qByteArrayFromBytes(record.payload)) \
            throw StorageError(StorageErrorKind::InvalidInput, \
                               "invalid draft hydraulic entity: " + error.toStdString()); \
        network.name.append(*entity); \
        return; \
    } \
    ++ordinal;
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(APPEND_DECODED)
#undef APPEND_DECODED
    (void)ordinal;
    throw StorageError(StorageErrorKind::InvalidInput, "record is not a hydraulic entity");
}

QByteArray settingsBytes(const Manifest& manifest) {
    const QByteArray bytes = ModelCodec<NetworkHydraulicDistribution>::encode(manifest.metadata);
    if (bytes.isEmpty())
        throw StorageError(StorageErrorKind::Internal, "cannot encode hydraulic network settings");
    return bytes;
}

// The network owning member `key` in `view` (member -> chunk -> root).
std::optional<Key> owningNetwork(const EngineeringCandidateView& view, const Key& key) {
    std::optional<Key> owner;
    for (const Key& chunk : engineeringReferrersOfKind(view, key, chunkKind))
        for (const Key& root : engineeringReferrersOfKind(view, chunk, hydraulicDistributionNetworkKind)) {
            if (owner && *owner != root)
                throw StorageError(StorageErrorKind::InvalidInput,
                                   "hydraulic entity belongs to multiple networks");
            owner = root;
        }
    return owner;
}

// One changed or newly entered member: canonical payload, values, and every
// reference, checked with the canonical network validator on a small network
// holding the member and the members it references.
void checkNetworkMember(const EngineeringCandidateView& after, const QUuid& networkId,
                        const Key& networkKey, const Key& key) {
    const std::optional<ModelRecord> record = after.get(key);
    if (!record) throw StorageError(StorageErrorKind::InvalidInput, "missing hydraulic entity");
    const std::optional<std::size_t> collection = collectionOfKind(record->kind);
    if (!collection) throw StorageError(StorageErrorKind::InvalidInput, "record is not a hydraulic entity");
    const QUuid uuid = uuidFromKey(key);
    NetworkHydraulicDistribution local;
    local.uuid = networkId;
    appendDecodedMember(local, *record, uuid);
    for (const Key& target : record->references) {
        if (target == key) continue;
        const std::optional<ModelRecord> referenced = after.get(target);
        if (!referenced || !isHydraulicMemberKind(referenced->kind) ||
            owningNetwork(after, target) != networkKey)
            throw StorageError(StorageErrorKind::InvalidInput,
                               "hydraulic reference target is not a member of this network");
        appendDecodedMember(local, *referenced, uuidFromKey(target));
    }
    const aowis::dvmdb::HydraulicDependencyValidation validated =
        aowis::dvmdb::validateHydraulicDistributionNetworkWithDependencies(local);
    const QString prefix = QLatin1String(entityPathNames[*collection]) + QLatin1Char('[') +
                           uuid.toString(QUuid::WithoutBraces) + QLatin1Char(']');
    for (const aowis::dvmdb::ModelValidationIssue& issue : validated.report.issues) {
        if (issue.path == prefix || issue.path.startsWith(prefix + QLatin1Char('.')))
            throw StorageError(StorageErrorKind::InvalidInput,
                               "draft hydraulic entity invalid: " + issue.path.toStdString() +
                               ": " + issue.description.toStdString());
    }
    std::set<Key> canonical;
    for (const aowis::dvmdb::HydraulicDependency& dependency : validated.dependencies)
        if (dependency.source_uuid == uuid && !dependency.target_uuid.isNull())
            canonical.insert(keyFromUuid(dependency.target_uuid));
    if (std::vector<Key>(canonical.begin(), canonical.end()) != record->references)
        throw StorageError(StorageErrorKind::InvalidInput,
                           "draft hydraulic dependencies disagree with canonical model");
}

// UUIDs the network settings reference (options, report selection, MSX).
std::set<Key> settingsReferences(const Manifest& manifest) {
    NetworkHydraulicDistribution settings = manifest.metadata;
    clearCollections(settings);
    const aowis::dvmdb::HydraulicDependencyValidation validated =
        aowis::dvmdb::validateHydraulicDistributionNetworkWithDependencies(settings);
    std::set<Key> targets;
    for (const aowis::dvmdb::HydraulicDependency& dependency : validated.dependencies)
        if (dependency.source_uuid == settings.uuid && !dependency.target_uuid.isNull())
            targets.insert(keyFromUuid(dependency.target_uuid));
    return targets;
}

} // namespace

QByteArray hydraulicRootImageOfRecord(const ModelRecord& root) {
    if (root.kind != hydraulicDistributionNetworkKind)
        throw StorageError(StorageErrorKind::InvalidInput, "record is not a network root");
    const QByteArray image = aowis::model::hydraulicDistributionRootImage(
        decodeManifest(qByteArrayFromBytes(root.payload)).metadata);
    if (image.isEmpty())
        throw StorageError(StorageErrorKind::Internal, "cannot encode network settings image");
    return image;
}

QList<QUuid> hydraulicCollectionMembers(
    const std::function<std::optional<ModelRecord>(const Key&)>& read,
    const QUuid& networkId, std::size_t collection) {
    if (collection >= collectionCount)
        throw StorageError(StorageErrorKind::InvalidInput, "unknown hydraulic collection");
    const std::optional<ModelRecord> root = read(keyFromUuid(networkId));
    if (!root || root->kind != hydraulicDistributionNetworkKind)
        throw StorageError(StorageErrorKind::NotFound, "hydraulic distribution network not found");
    Manifest manifest = decodeManifest(qByteArrayFromBytes(root->payload));
    if (manifest.metadata.uuid != networkId)
        throw StorageError(StorageErrorKind::Corruption, "network root UUID mismatch");
    checkRoot(manifest, *root);
    loadMembersUsing(read, manifest, collection);
    return manifest.members[collection];
}

HydraulicNetworkSummary hydraulicNetworkSummary(
    const std::function<std::optional<ModelRecord>(const Key&)>& read, const QUuid& networkId) {
    const std::optional<ModelRecord> root = read(keyFromUuid(networkId));
    if (!root || root->kind != hydraulicDistributionNetworkKind)
        throw StorageError(StorageErrorKind::NotFound, "hydraulic distribution network not found");
    Manifest manifest = decodeManifest(qByteArrayFromBytes(root->payload));
    if (manifest.metadata.uuid != networkId)
        throw StorageError(StorageErrorKind::Corruption, "network root UUID mismatch");
    checkRoot(manifest, *root);
    loadMembersUsing(read, manifest);
    HydraulicNetworkSummary summary;
    summary.uuid = networkId;
    summary.title = manifest.metadata.title_line_1;
    for (const QList<QUuid>& members : manifest.members)
        summary.counts.push_back(static_cast<std::size_t>(members.size()));
    return summary;
}

std::optional<std::size_t> hydraulicCollectionForKind(std::uint16_t kind) {
    return collectionOfKind(kind);
}

std::size_t hydraulicCollectionCount() { return collectionCount; }

QString hydraulicCollectionTypeName(std::size_t collection) {
    std::size_t ordinal = 0;
#define COLLECTION_TYPE_NAME(name, type, kind) \
    if (ordinal == collection) return QStringLiteral(#type); \
    ++ordinal;
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(COLLECTION_TYPE_NAME)
#undef COLLECTION_TYPE_NAME
    throw StorageError(StorageErrorKind::InvalidInput, "unknown hydraulic collection");
}

std::optional<std::pair<QUuid, std::size_t>> hydraulicChunkCollection(const ModelRecord& chunk) {
    if (chunk.kind != chunkKind) return std::nullopt;
    QDataStream stream(qByteArrayFromBytes(chunk.payload));
    stream.setVersion(QDataStream::Qt_6_0);
    quint32 magic = 0;
    quint32 version = 0;
    QUuid network;
    quint32 collection = 0;
    stream >> magic >> version >> network >> collection;
    if (stream.status() != QDataStream::Ok || magic != chunkMagic || version != chunkVersion ||
        network.isNull() || collection >= collectionCount)
        throw StorageError(StorageErrorKind::Corruption, "invalid membership chunk payload");
    // Full canonical check (members, reference index) of the same chunk.
    (void)decodeChunk(chunk, network, collection);
    return std::pair<QUuid, std::size_t>{network, static_cast<std::size_t>(collection)};
}

bool hydraulicRootSettingsChanged(const std::optional<ModelRecord>& before,
                                  const std::optional<ModelRecord>& after) {
    if (!before || !after) return true;
    if (before->kind != hydraulicDistributionNetworkKind ||
        after->kind != hydraulicDistributionNetworkKind) return true;
    return settingsBytes(decodeManifest(qByteArrayFromBytes(before->payload))) !=
           settingsBytes(decodeManifest(qByteArrayFromBytes(after->payload)));
}

bool checkDraftHydraulicNetworkDelta(const EngineeringCandidateView& before,
                                     const EngineeringCandidateView& after,
                                     const QUuid& networkId,
                                     const std::vector<ModelChange>& delta) {
    const Key networkKey = keyFromUuid(networkId);
    const std::optional<ModelRecord> oldRoot = before.get(networkKey);
    const std::optional<ModelRecord> newRoot = after.get(networkKey);
    if (hydraulicRootSettingsChanged(oldRoot, newRoot)) return false;
    const Manifest old = decodeManifest(qByteArrayFromBytes(oldRoot->payload));
    const Manifest now = decodeManifest(qByteArrayFromBytes(newRoot->payload));
    if (now.metadata.uuid != networkId)
        throw StorageError(StorageErrorKind::InvalidInput, "draft network root UUID mismatch");
    checkRoot(now, *newRoot);
    std::set<Key> changed;
    for (const ModelChange& change : delta) changed.insert(change.key);

    // Chunks: new, changed or listed under another collection are checked
    // like the complete loader does; unchanged chunks keep their members.
    std::map<Key, std::size_t> oldCollectionOf;
    for (std::size_t index = 0; index < collectionCount; ++index)
        for (const QUuid& id : old.chunks[index]) oldCollectionOf.emplace(keyFromUuid(id), index);
    std::set<Key> newChunks;
    std::set<Key> leftMembers;    // members of rewritten/dropped chunks (before)
    std::set<Key> enteredMembers; // members of new/rewritten chunks (after)
    for (std::size_t index = 0; index < collectionCount; ++index) {
        for (const QUuid& id : now.chunks[index]) {
            const Key chunkKey = keyFromUuid(id);
            newChunks.insert(chunkKey);
            const std::map<Key, std::size_t>::const_iterator previous = oldCollectionOf.find(chunkKey);
            if (previous != oldCollectionOf.end() && previous->second == index &&
                !changed.contains(chunkKey)) continue;
            const std::optional<ModelRecord> chunkRecord = after.get(chunkKey);
            if (!chunkRecord)
                throw StorageError(StorageErrorKind::InvalidInput, "missing hydraulic membership chunk");
            const MemberChunk chunk = decodeChunk(*chunkRecord, networkId, index);
            const std::uint16_t memberKind = hydraulicMemberKindForCollection(index);
            for (const QUuid& member : chunk.members) {
                const std::optional<ModelRecord> memberRecord = after.get(keyFromUuid(member));
                if (!memberRecord || memberRecord->kind != memberKind)
                    throw StorageError(StorageErrorKind::InvalidInput,
                                       "missing or wrong-type draft hydraulic entity");
                enteredMembers.insert(keyFromUuid(member));
            }
        }
    }
    for (const std::pair<const Key, std::size_t>& entry : oldCollectionOf) {
        if (newChunks.contains(entry.first) && !changed.contains(entry.first)) continue;
        const std::optional<ModelRecord> chunkRecord = before.get(entry.first);
        if (!chunkRecord)
            throw StorageError(StorageErrorKind::Corruption, "missing hydraulic membership chunk in base");
        for (const QUuid& member : decodeChunk(*chunkRecord, networkId, entry.second).members)
            leftMembers.insert(keyFromUuid(member));
    }
    // Members that left the network (deleted, or moved to another one).
    std::set<Key> removed;
    for (const Key& member : leftMembers) {
        if (enteredMembers.contains(member)) continue;
        if (after.get(member)) return false; // moved: the complete loader decides
        removed.insert(member);
    }
    if (!removed.empty()) {
        for (const Key& target : settingsReferences(now))
            if (removed.contains(target))
                throw StorageError(StorageErrorKind::InvalidInput,
                                   "network settings reference a removed hydraulic entity");
    }

    // Members to check: changed records of this network, members that newly
    // entered it, and demand points attached to a changed pipe.
    std::set<Key> toCheck;
    for (const Key& member : enteredMembers)
        if (!leftMembers.contains(member)) toCheck.insert(member);
    for (const ModelChange& change : delta) {
        if (!change.record || !isHydraulicMemberKind(change.record->kind)) continue;
        if (owningNetwork(after, change.key) != networkKey) continue;
        toCheck.insert(change.key);
        if (change.record->kind == pipeKind) {
            for (const Key& referrer : engineeringReferrersOfKind(
                     after, change.key, 207)) // demand points
                toCheck.insert(referrer);
        }
    }
    for (const Key& member : toCheck) checkNetworkMember(after, networkId, networkKey, member);
    return true;
}

void materializeDraftMembership(
    const std::function<std::optional<ModelRecord>(const Key&)>& readCurrent,
    const std::vector<DraftMembershipIntent>& intents,
    std::vector<ModelChange>& changes) {
    if (intents.empty()) return;
    if (intents.size() > 128)
        throw StorageError(StorageErrorKind::InvalidInput, "too many hydraulic membership intents");
    static constexpr std::array<std::uint16_t, collectionCount> kinds = {
#define MEMBERSHIP_KIND(name, type, kind) static_cast<std::uint16_t>(kind),
        AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(MEMBERSHIP_KIND)
#undef MEMBERSHIP_KIND
    };
    const std::function<void(std::uint16_t, const Key&, const ModelRecord&)> validatePayload =
        [](std::uint16_t expectedKind, const Key& entityId, const ModelRecord& record) {
        const QUuid uuid = uuidFromKey(entityId);
        const QByteArray payload = qByteArrayFromBytes(record.payload);
#define CHECK_CANONICAL(name, type, typeKind) \
        if (expectedKind == typeKind) { \
            QString error; \
            const std::optional<type> decoded = ModelCodec<type>::decode(payload, &error); \
            if (!decoded || decoded->uuid != uuid || \
                ModelCodec<type>::encode(*decoded) != payload) \
                throw StorageError(StorageErrorKind::InvalidInput, \
                    "invalid canonical hydraulic entity payload"); \
            return; \
        }
        AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(CHECK_CANONICAL)
#undef CHECK_CANONICAL
        throw StorageError(StorageErrorKind::InvalidInput, "unsupported hydraulic entity kind");
    };
    std::map<Key, std::optional<ModelRecord>> incoming;
    for (const ModelChange& change : changes)
        if (!incoming.emplace(change.key, change.record).second)
            throw StorageError(StorageErrorKind::InvalidInput, "duplicate draft entity change");
    std::map<Key, std::vector<DraftMembershipIntent>> grouped;
    std::set<Key> seenMembers;
    for (const DraftMembershipIntent& intent : intents) {
        if (intent.collection >= collectionCount ||
            kinds[intent.collection] != intent.kind ||
            intent.network == intent.member ||
            !seenMembers.insert(intent.member).second)
            throw StorageError(StorageErrorKind::InvalidInput,
                               "invalid or duplicate hydraulic membership intent");
        const std::map<Key, std::optional<ModelRecord>>::const_iterator proposed =
            incoming.find(intent.member);
        if (proposed == incoming.end() || proposed->second.has_value() != intent.inserted ||
            (intent.inserted && proposed->second->kind != intent.kind))
            throw StorageError(StorageErrorKind::InvalidInput,
                               "membership intent disagrees with candidate entity change");
        if (intent.inserted)
            validatePayload(intent.kind, intent.member, *proposed->second);
        const std::optional<ModelRecord> previous = readCurrent(intent.member);
        if (intent.inserted ? previous.has_value()
                            : !previous.has_value() || previous->kind != intent.kind)
            throw StorageError(StorageErrorKind::Conflict,
                               "hydraulic membership conflicts with staged entity state");
        grouped[intent.network].push_back(intent);
    }
    // Never accept user-supplied native manifest/chunk writes in the same batch.
    for (const ModelChange& change : changes)
        if (change.record && (change.record->kind == hydraulicDistributionNetworkKind ||
                              change.record->kind == chunkKind))
            throw StorageError(StorageErrorKind::InvalidInput,
                               "internal hydraulic records are server-owned");

    std::vector<ModelChange> nativeChanges;
    for (const std::pair<const Key, std::vector<DraftMembershipIntent>>& group : grouped) {
        const QUuid networkId = uuidFromKey(group.first);
        if (networkId.isNull())
            throw StorageError(StorageErrorKind::InvalidInput, "invalid hydraulic distribution network UUID");
        if (incoming.contains(group.first))
            throw StorageError(StorageErrorKind::InvalidInput,
                               "network metadata and membership cannot change together");
        const std::optional<ModelRecord> root = readCurrent(group.first);
        if (!root || root->kind != hydraulicDistributionNetworkKind)
            throw StorageError(StorageErrorKind::Conflict,
                               "hydraulic membership requires an existing network root");
        Manifest manifest = decodeManifest(qByteArrayFromBytes(root->payload));
        if (manifest.metadata.uuid != networkId)
            throw StorageError(StorageErrorKind::Corruption, "wrong hydraulic distribution network root identity");
        checkRoot(manifest, *root);
        // Read only the affected collections. Unchanged hydraulic lists and
        // their chunks are never decoded or rewritten for this draft Save.
        std::set<std::size_t> touchedCollections;
        for (const DraftMembershipIntent& intent : group.second)
            touchedCollections.insert(intent.collection);
        for (const std::size_t collection : touchedCollections)
            loadMembersUsing(readCurrent, manifest, collection);
        std::set<Key> allMembers = memberKeys(manifest);
        std::map<Key, std::optional<ModelRecord>> changedChunks;
        bool rootChanged = false;
        for (const DraftMembershipIntent& intent : group.second) {
            const std::size_t collection = intent.collection;
            const QUuid memberId = uuidFromKey(intent.member);
            if (memberId.isNull())
                throw StorageError(StorageErrorKind::InvalidInput, "invalid hydraulic member UUID");
            QList<QUuid>& chunkIds = manifest.chunks[collection];
            if (intent.inserted) {
                if (!allMembers.insert(intent.member).second)
                    throw StorageError(StorageErrorKind::Conflict,
                                       "hydraulic entity already belongs to network");
                manifest.members[collection].append(memberId);
                bool appended = false;
                if (!chunkIds.isEmpty()) {
                    const Key lastKey = keyFromUuid(chunkIds.last());
                    const std::map<Key, std::optional<ModelRecord>>::const_iterator staged =
                        changedChunks.find(lastKey);
                    const std::optional<ModelRecord> last = staged == changedChunks.end()
                        ? readCurrent(lastKey) : staged->second;
                    if (!last)
                        throw StorageError(StorageErrorKind::Corruption, "missing last membership chunk");
                    MemberChunk lastChunk = decodeChunk(*last, networkId, collection);
                    if (lastChunk.members.size() < chunkCapacity) {
                        lastChunk.members.append(memberId);
                        changedChunks[lastKey] = encodeChunk(lastChunk);
                        appended = true;
                    }
                }
                if (!appended) {
                    if (manifest.nextChunk[collection] == std::numeric_limits<quint32>::max())
                        throw StorageError(StorageErrorKind::LimitExceeded,
                                           "hydraulic chunk serial exhausted");
                    const QUuid chunkId = chunkUuid(networkId, collection,
                                                    manifest.nextChunk[collection]++);
                    const Key chunkKey = keyFromUuid(chunkId);
                    // A chunk of this network dropped earlier in the same
                    // batch may be re-created under its UUID (see removal).
                    const std::map<Key, std::optional<ModelRecord>>::const_iterator dropped =
                        changedChunks.find(chunkKey);
                    if (dropped != changedChunks.end() ? dropped->second.has_value()
                                                       : readCurrent(chunkKey).has_value())
                        throw StorageError(StorageErrorKind::Conflict,
                                           "hydraulic membership chunk identity collision");
                    chunkIds.append(chunkId);
                    changedChunks[chunkKey] = encodeChunk(MemberChunk{
                        networkId, collection, QList<QUuid>{memberId}});
                    rootChanged = true;
                }
            } else {
                if (!allMembers.erase(intent.member) ||
                    !manifest.members[collection].removeOne(memberId))
                    throw StorageError(StorageErrorKind::Conflict,
                                       "hydraulic entity is absent from expected collection");
                bool removed = false;
                for (qsizetype index = 0; index < chunkIds.size(); ++index) {
                    const Key chunkKey = keyFromUuid(chunkIds.at(index));
                    const std::map<Key, std::optional<ModelRecord>>::const_iterator staged =
                        changedChunks.find(chunkKey);
                    const std::optional<ModelRecord> old = staged == changedChunks.end()
                        ? readCurrent(chunkKey) : staged->second;
                    if (!old)
                        throw StorageError(StorageErrorKind::Corruption, "missing membership chunk");
                    MemberChunk chunk = decodeChunk(*old, networkId, collection);
                    if (!chunk.members.removeOne(memberId)) continue;
                    if (chunk.members.isEmpty()) {
                        // Dropping the newest chunk also returns its serial,
                        // so removing the member just appended restores the
                        // previous root bytes exactly (History undoes an
                        // unborn journal this way and must replay it back).
                        if (index + 1 == chunkIds.size() && manifest.nextChunk[collection] > 0 &&
                            chunkUuid(networkId, collection, manifest.nextChunk[collection] - 1) ==
                                chunkIds.at(index))
                            --manifest.nextChunk[collection];
                        changedChunks[chunkKey] = std::nullopt;
                        chunkIds.removeAt(index);
                        rootChanged = true;
                    } else {
                        changedChunks[chunkKey] = encodeChunk(chunk);
                    }
                    removed = true;
                    break;
                }
                if (!removed)
                    throw StorageError(StorageErrorKind::Corruption,
                                       "member missing from declared hydraulic chunk");
            }
        }
        for (const std::pair<const Key, std::optional<ModelRecord>>& change : changedChunks)
            nativeChanges.push_back(ModelChange{change.first, change.second});
        if (rootChanged) {
            ModelRecord changedRoot = *root;
            changedRoot.payload = bytesFromQByteArray(encodeManifest(manifest));
            changedRoot.references = chunkKeys(manifest);
            nativeChanges.push_back(ModelChange{group.first, std::move(changedRoot)});
        }
    }
    if (changes.size() + nativeChanges.size() > 4096)
        throw StorageError(StorageErrorKind::LimitExceeded,
                           "hydraulic membership draft has too many native changes");
    // The incoming vector is untouched if any intent fails validation.
    changes.insert(changes.end(), nativeChanges.begin(), nativeChanges.end());
}


using CandidateReader = std::function<std::optional<ModelRecord>(const Key&)>;
using CandidateSetter = std::function<void(const Key&, std::optional<ModelRecord>)>;

// Root metadata merges field by field (MODEL's "hydraulic.network_root"
// merge: scalar fields, option-group fields, project units per quantity).
// Unresolved field conflicts are reported in *conflictingFields; explicit
// fieldChoices for exactly those names resolve them.
//
// Membership is NOT merged here. Collections are sets and their chunks are a
// storage layout: the merged root keeps the target's chunk list as a
// placeholder, and reconcileHydraulicMembership() rebuilds the membership of
// every network from the three tips before the candidate is validated.
std::optional<ModelRecord> mergeHydraulicRootRecord(
    const ModelRecord& base, const ModelRecord& target, const ModelRecord& source,
    const QMap<QString, bool>& fieldChoices = {},
    std::vector<std::string>* conflictingFields = nullptr) {
    if (base.kind != hydraulicDistributionNetworkKind || target.kind != base.kind ||
        source.kind != base.kind) return std::nullopt;
    const Manifest ancestor = decodeManifest(qByteArrayFromBytes(base.payload));
    const Manifest left = decodeManifest(qByteArrayFromBytes(target.payload));
    const Manifest right = decodeManifest(qByteArrayFromBytes(source.payload));
    if (ancestor.metadata.uuid != left.metadata.uuid ||
        ancestor.metadata.uuid != right.metadata.uuid) return std::nullopt;
    const QByteArray baseMetadata = aowis::model::hydraulicDistributionRootImage(ancestor.metadata);
    const QByteArray leftMetadata = aowis::model::hydraulicDistributionRootImage(left.metadata);
    const QByteArray rightMetadata = aowis::model::hydraulicDistributionRootImage(right.metadata);
    if (baseMetadata.isEmpty() || leftMetadata.isEmpty() || rightMetadata.isEmpty())
        return std::nullopt;
    Manifest merged = left;
    if (leftMetadata == baseMetadata) merged.metadata = right.metadata;
    if (leftMetadata != rightMetadata && leftMetadata != baseMetadata &&
        rightMetadata != baseMetadata) {
        const std::optional<aowis::dvmdb::ModelFieldMerge> fields =
            aowis::dvmdb::mergeModelFields(ancestor.metadata.uuid,
                QStringLiteral("hydraulic.network_root"),
                baseMetadata, leftMetadata, rightMetadata, fieldChoices);
        if (!fields) return std::nullopt;
        if (!fields->conflicting_fields.isEmpty()) {
            if (conflictingFields != nullptr)
                for (const QString& field : fields->conflicting_fields)
                    conflictingFields->push_back(field.toStdString());
            return std::nullopt;
        }
        const std::optional<NetworkHydraulicDistribution> metadata =
            aowis::model::decodeHydraulicDistributionRootImage(fields->content);
        if (!metadata || metadata->uuid != ancestor.metadata.uuid) return std::nullopt;
        merged.metadata = *metadata;
    }
    for (std::size_t i = 0; i < collectionCount; ++i)
        merged.nextChunk[i] = std::max(left.nextChunk[i], right.nextChunk[i]);
    ModelRecord record;
    record.kind = hydraulicDistributionNetworkKind;
    record.payload = bytesFromQByteArray(encodeManifest(merged));
    record.references = chunkKeys(merged);
    return record;
}

// Membership chunks are a storage layout, not model data. Any concurrent
// difference of a chunk (both sides changed it, one side removed it, or both
// created it under the same deterministic serial UUID) keeps one side's
// record as a placeholder; reconcileHydraulicMembership() then rebuilds or
// removes it. Everything else is left to the normal conflict handling.
MergeResolution resolveHydraulicStructure(const Key&,
    const std::optional<ModelRecord>& ancestor,
    const std::optional<ModelRecord>& target,
    const std::optional<ModelRecord>& source) {
    const ModelRecord* example = target ? &*target : (source ? &*source : nullptr);
    if (example == nullptr || example->kind != chunkKind) return MergeResolution{};
    for (const std::optional<ModelRecord>* record : {&ancestor, &target, &source})
        if (*record && (*record)->kind != chunkKind) return MergeResolution{};
    return MergeResolution{*example, {}};
}

// The membership of one network at one immutable tip: its root manifest,
// each collection's member set (canonical order) and the members of each of
// its chunks.
struct TipMembership {
    Manifest manifest;
    std::map<Key, QList<QUuid>> chunkMembers;
    std::array<QSet<QUuid>, collectionCount> sets;
};

std::optional<TipMembership> tipMembership(const CandidateReader& read, const Key& networkKey) {
    const std::optional<ModelRecord> root = read(networkKey);
    if (!root || root->kind != hydraulicDistributionNetworkKind) return std::nullopt;
    TipMembership tip;
    tip.manifest = decodeManifest(qByteArrayFromBytes(root->payload));
    if (tip.manifest.metadata.uuid != uuidFromKey(networkKey))
        throw StorageError(StorageErrorKind::Corruption, "hydraulic root UUID mismatch in merge");
    checkRoot(tip.manifest, *root);
    std::set<Key> seen;
    for (std::size_t collection = 0; collection < collectionCount; ++collection) {
        for (const QUuid& chunkId : tip.manifest.chunks[collection]) {
            const std::optional<ModelRecord> record = read(keyFromUuid(chunkId));
            if (!record)
                throw StorageError(StorageErrorKind::Corruption, "missing hydraulic membership chunk in merge");
            const MemberChunk chunk = decodeChunk(*record, tip.manifest.metadata.uuid, collection);
            for (const QUuid& member : chunk.members) {
                if (!seen.insert(keyFromUuid(member)).second)
                    throw StorageError(StorageErrorKind::Corruption, "duplicate network member in merge");
                tip.manifest.members[collection].append(member);
                tip.sets[collection].insert(member);
            }
            tip.chunkMembers.emplace(keyFromUuid(chunkId), chunk.members);
        }
        sortCanonically(tip.manifest.members[collection]);
    }
    return tip;
}

// Three-way merge of one collection's member SET. A member removed on either
// side is removed, a member added on either side is kept. A collection has no
// order, so this never conflicts. (Delete-versus-edit of the entity record
// itself is still a native conflict that needs an explicit object choice.)
QSet<QUuid> mergeMemberSets(const QSet<QUuid>& base, const QSet<QUuid>& target,
                            const QSet<QUuid>& source) {
    if (target == base) return source;
    if (source == base) return target;
    QSet<QUuid> merged;
    for (const QUuid& id : target)
        if (!base.contains(id) || source.contains(id)) merged.insert(id);
    for (const QUuid& id : source)
        if (!base.contains(id)) merged.insert(id);
    return merged;
}

// Rebuilds the membership (root chunk lists and chunk records) of every
// network in the merge candidate from the three immutable tips:
//  * each collection is the three-way merge of its member sets;
//  * an explicitly chosen surviving entity stays a member where the chosen
//    side had it, even if the other side removed it; a chosen deletion (no
//    record in the candidate) is not a member;
//  * chunks keep the target's layout, then the source's, so unchanged chunks
//    keep their bytes; new members fill the last chunk, then new chunks.
// Chunk size limits, emptied chunks and chunks created independently under
// the same serial UUID are therefore never merge conflicts. Runs before the
// reference preflight and the complete candidate validation.
std::optional<std::string> reconcileHydraulicMembership(
    const MergeCandidate& candidate, const CandidateSetter& set,
    const CandidateReader& ancestor, const CandidateReader& target,
    const CandidateReader& source, const std::map<Key, MergeChoiceSide>& choices) {
    try {
        for (const std::pair<const Key, MergeChoiceSide>& choice : choices) {
            for (const CandidateReader* reader : {&ancestor, &target, &source}) {
                const std::optional<ModelRecord> record = (*reader)(choice.first);
                if (record && (record->kind == hydraulicDistributionNetworkKind ||
                               record->kind == chunkKind))
                    return std::string("internal membership records cannot be selected directly");
            }
        }
        std::vector<Key> networks;
        candidate.forEach([&networks](const Key& key, const ModelRecord& record) {
            if (record.kind == hydraulicDistributionNetworkKind) networks.push_back(key);
        });
        std::set<Key> keptChoices;
        for (const Key& networkKey : networks) {
            const std::optional<ModelRecord> rootRecord = candidate.get(networkKey);
            if (!rootRecord)
                throw StorageError(StorageErrorKind::Corruption, "merge candidate lost a network root");
            Manifest merged = decodeManifest(qByteArrayFromBytes(rootRecord->payload));
            const QUuid networkId = uuidFromKey(networkKey);
            if (merged.metadata.uuid != networkId)
                throw StorageError(StorageErrorKind::Corruption, "hydraulic root UUID mismatch in merge");
            const std::optional<TipMembership> baseTip = tipMembership(ancestor, networkKey);
            const std::optional<TipMembership> leftTip = tipMembership(target, networkKey);
            const std::optional<TipMembership> rightTip = tipMembership(source, networkKey);
            if (baseTip && (!leftTip || !rightTip))
                return std::string("hydraulic distribution network deletion requires an explicit resolution");
            if (!leftTip && !rightTip)
                throw StorageError(StorageErrorKind::Corruption, "merged network root exists on neither tip");
            bool rootChanged = false;
            for (std::size_t collection = 0; collection < collectionCount; ++collection) {
                const std::uint16_t memberKind = hydraulicMemberKindForCollection(collection);
                const QSet<QUuid> empty;
                const QSet<QUuid>& baseSet = baseTip ? baseTip->sets[collection] : empty;
                const QSet<QUuid>& leftSet = leftTip ? leftTip->sets[collection] : empty;
                const QSet<QUuid>& rightSet = rightTip ? rightTip->sets[collection] : empty;
                QSet<QUuid> members = mergeMemberSets(baseSet, leftSet, rightSet);
                for (const std::pair<const Key, MergeChoiceSide>& choice : choices) {
                    const QUuid id = uuidFromKey(choice.first);
                    const QSet<QUuid>& chosenSide =
                        choice.second == MergeChoiceSide::Source ? rightSet : leftSet;
                    if (chosenSide.contains(id)) members.insert(id);
                }
                // The members are exactly the surviving entity records. A
                // member present unchanged on all three tips cannot have lost
                // its record; every other member is checked.
                QList<QUuid> ordered;
                ordered.reserve(members.size());
                for (const QUuid& id : members) {
                    const Key key = keyFromUuid(id);
                    if (!(baseSet.contains(id) && leftSet.contains(id) && rightSet.contains(id))) {
                        const std::optional<ModelRecord> record = candidate.get(key);
                        if (!record) continue; // deleted on one side, or a chosen deletion
                        if (record->kind != memberKind)
                            return std::string("merged hydraulic member has the wrong record kind");
                    }
                    if (choices.contains(key)) keptChoices.insert(key);
                    ordered.append(id);
                }
                sortCanonically(ordered);

                // Every chunk UUID this collection uses on any tip or in the
                // candidate root: reused for the layout or removed below.
                std::set<Key> knownChunks;
                quint32 serial = merged.nextChunk[collection];
                for (const std::optional<TipMembership>* tip : {&baseTip, &leftTip, &rightTip}) {
                    if (!*tip) continue;
                    for (const QUuid& chunkId : (*tip)->manifest.chunks[collection])
                        knownChunks.insert(keyFromUuid(chunkId));
                    serial = std::max(serial, (*tip)->manifest.nextChunk[collection]);
                }
                for (const QUuid& chunkId : merged.chunks[collection])
                    knownChunks.insert(keyFromUuid(chunkId));

                QSet<QUuid> remaining(ordered.cbegin(), ordered.cend());
                QList<QUuid> layoutIds;
                std::vector<QList<QUuid>> layoutMembers;
                std::set<Key> layoutKeys;
                for (const std::optional<TipMembership>* tip : {&leftTip, &rightTip}) {
                    if (!*tip) continue;
                    for (const QUuid& chunkId : (*tip)->manifest.chunks[collection]) {
                        const Key chunkKey = keyFromUuid(chunkId);
                        if (layoutKeys.contains(chunkKey)) continue;
                        QList<QUuid> kept;
                        for (const QUuid& member : (*tip)->chunkMembers.at(chunkKey))
                            if (remaining.remove(member)) kept.append(member);
                        if (kept.isEmpty()) continue;
                        layoutKeys.insert(chunkKey);
                        layoutIds.append(chunkId);
                        layoutMembers.push_back(std::move(kept));
                    }
                }
                QList<QUuid> spill(remaining.cbegin(), remaining.cend());
                sortCanonically(spill);
                qsizetype next = 0;
                if (!layoutMembers.empty()) {
                    QList<QUuid>& last = layoutMembers.back();
                    while (next < spill.size() && last.size() < chunkCapacity)
                        last.append(spill.at(next++));
                }
                while (next < spill.size()) {
                    Key chunkKey{};
                    QUuid chunkId;
                    do {
                        if (serial == std::numeric_limits<quint32>::max())
                            throw StorageError(StorageErrorKind::LimitExceeded,
                                               "hydraulic chunk serial exhausted during merge");
                        chunkId = chunkUuid(networkId, collection, serial++);
                        chunkKey = keyFromUuid(chunkId);
                    } while (knownChunks.contains(chunkKey) || candidate.get(chunkKey));
                    knownChunks.insert(chunkKey);
                    layoutKeys.insert(chunkKey);
                    layoutIds.append(chunkId);
                    layoutMembers.push_back(spill.mid(next, chunkCapacity));
                    next += chunkCapacity;
                }

                for (std::size_t index = 0; index < layoutMembers.size(); ++index) {
                    const Key chunkKey = keyFromUuid(layoutIds.at(static_cast<qsizetype>(index)));
                    ModelRecord expected = encodeChunk(MemberChunk{
                        networkId, collection, layoutMembers[index]});
                    const std::optional<ModelRecord> current = candidate.get(chunkKey);
                    if (!current || current->kind != expected.kind ||
                        current->payload != expected.payload ||
                        current->references != expected.references)
                        set(chunkKey, std::move(expected));
                }
                for (const Key& chunkKey : knownChunks)
                    if (!layoutKeys.contains(chunkKey) && candidate.get(chunkKey))
                        set(chunkKey, std::nullopt);
                if (merged.chunks[collection] != layoutIds) {
                    merged.chunks[collection] = layoutIds;
                    rootChanged = true;
                }
                if (merged.nextChunk[collection] != serial) {
                    merged.nextChunk[collection] = serial;
                    rootChanged = true;
                }
            }
            if (rootChanged) {
                ModelRecord root = *rootRecord;
                root.payload = bytesFromQByteArray(encodeManifest(merged));
                root.references = chunkKeys(merged);
                set(networkKey, std::move(root));
            }
        }
        // A chosen surviving hydraulic entity must still belong to a network.
        for (const std::pair<const Key, MergeChoiceSide>& choice : choices) {
            const std::optional<ModelRecord> kept = candidate.get(choice.first);
            if (kept && isHydraulicMemberKind(kept->kind) && !keptChoices.contains(choice.first))
                return std::string("chosen entity has no historical network membership");
        }
        return std::nullopt;
    } catch (const std::exception& error) {
        return std::string(error.what());
    }
}

// A field-merged member: its outgoing reference index, exactly as every writer
// stores it, and the first MODEL value-rule violation of the merged values
// (empty when valid). Two individually valid sides can combine into invalid
// values, for example a raised initial tank level with a lowered maximum.
struct MergedMember {
    std::vector<Key> references;
    std::string valueIssue;
};

// nullopt for a payload that is not canonical.
std::optional<MergedMember> inspectMergedMember(std::uint16_t kind, const QByteArray& payload,
                                                const QUuid& uuid) {
#define INSPECT_MERGED_MEMBER(name, type, memberKind) \
    if (kind == static_cast<std::uint16_t>(memberKind)) { \
        const std::optional<type> decoded = ModelCodec<type>::decode(payload); \
        if (!decoded || decoded->uuid != uuid || ModelCodec<type>::encode(*decoded) != payload) \
            return std::nullopt; \
        MergedMember member; \
        member.references = membershipReferences(HydraulicEntity{*decoded}); \
        const aowis::dvmdb::ModelValidationReport values = \
            aowis::dvmdb::validateHydraulicEntityValues(*decoded); \
        if (!values.valid()) member.valueIssue = values.summary().toStdString(); \
        return member; \
    }
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(INSPECT_MERGED_MEMBER)
#undef INSPECT_MERGED_MEMBER
    return std::nullopt;
}

// Core has no Qt dependency. Only canonical, already-valid typed entities
// reach this resolver.
MergeResolution resolveHydraulicRecord(const Key& key, const ModelRecord& base,
                                        const ModelRecord& target, const ModelRecord& source,
                                        const QMap<QString, bool>& fieldChoices) {
    MergeResolution rejected{};
    if (base.kind == chunkKind) {
        // Placeholder only: reconcileHydraulicMembership() rebuilds chunks.
        if (target.kind != chunkKind || source.kind != chunkKind) return rejected;
        return MergeResolution{target, {}};
    }
    if (base.kind == hydraulicDistributionNetworkKind) {
        if (target.kind != base.kind || source.kind != base.kind) return rejected;
        // Field choices may only resolve root fields that actually conflict.
        if (!fieldChoices.isEmpty()) {
            std::vector<std::string> preview;
            try {
                (void)mergeHydraulicRootRecord(base, target, source, {}, &preview);
            } catch (const std::exception&) {
                throw StorageError(StorageErrorKind::Corruption,
                                   "cannot resolve fields of an invalid network root");
            }
            for (QMap<QString, bool>::const_iterator choice = fieldChoices.cbegin();
                 choice != fieldChoices.cend(); ++choice) {
                if (std::find(preview.begin(), preview.end(), choice.key().toStdString()) == preview.end())
                    throw StorageError(StorageErrorKind::InvalidInput,
                        "merge selection is not a conflicting field: " + choice.key().toStdString());
            }
        }
        try {
            const std::optional<ModelRecord> merged = mergeHydraulicRootRecord(
                base, target, source, fieldChoices, &rejected.conflictingFields);
            if (merged) return MergeResolution{*merged, {}};
        } catch (const std::exception&) {
            return MergeResolution{}; // conservative conflict
        }
        return rejected;
    }
    // A changed record kind is never a field merge. UUID references are
    // ordinary fields: one branch may rewire a pipe or change its material
    // while the other edits its diameter, and both changes are kept. The
    // merged entity's reference index is derived from the merged payload; the
    // reference preflight and the complete candidate validator then check
    // every target exactly as for a Commit.
    if (base.kind != target.kind || target.kind != source.kind)
        return rejected;
    QString kindName;
    // Map persisted kind codes to the codec's canonical field-merge descriptors.
    static const std::array<const char*, collectionCount> canonicalKinds = {
        "hydraulic.pipe_material", "hydraulic.pattern_time", "hydraulic.curve_tank_volume",
        "hydraulic.curve_pump_head", "hydraulic.curve_pump_efficiency",
        "hydraulic.curve_valve_headloss", "hydraulic.curve_valve_characteristic",
        "hydraulic.curve_generic", "hydraulic.reservoir", "hydraulic.junction",
        "hydraulic.tank", "hydraulic.demand_point", "hydraulic.pipe",
        "hydraulic.pump", "hydraulic.valve", "hydraulic.control_simple",
        "hydraulic.control_rule"
    };
    const std::array<std::uint16_t, collectionCount> kinds = {
#define MERGE_CODE(name, type, kind) static_cast<std::uint16_t>(kind),
        AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(MERGE_CODE)
#undef MERGE_CODE
    };
    for (std::size_t i = 0; i < kinds.size(); ++i)
        if (kinds[i] == base.kind) kindName = QString::fromLatin1(canonicalKinds[i]);
    if (kindName.isEmpty()) return rejected;
    const QByteArray baseBytes = qByteArrayFromBytes(base.payload);
    const QByteArray targetBytes = qByteArrayFromBytes(target.payload);
    const QByteArray sourceBytes = qByteArrayFromBytes(source.payload);
    if (!fieldChoices.isEmpty()) {
        const std::optional<aowis::dvmdb::ModelFieldMerge> preview =
            aowis::dvmdb::mergeModelFields(uuidFromKey(key), kindName,
                baseBytes, targetBytes, sourceBytes);
        if (!preview) throw StorageError(StorageErrorKind::Corruption, "cannot resolve fields of an invalid canonical model");
        for (QMap<QString, bool>::const_iterator choice = fieldChoices.cbegin();
             choice != fieldChoices.cend(); ++choice) {
            if (!preview->conflicting_fields.contains(choice.key()))
                throw StorageError(StorageErrorKind::InvalidInput, "merge selection is not a conflicting field: " +
                                         choice.key().toStdString());
        }
    }
    const std::optional<aowis::dvmdb::ModelFieldMerge> merged =
        aowis::dvmdb::mergeModelFields(uuidFromKey(key), kindName,
            baseBytes, targetBytes, sourceBytes, fieldChoices);
    if (!merged) return rejected;
    if (!merged->conflicting_fields.isEmpty()) {
        for (const QString& field : merged->conflicting_fields)
            rejected.conflictingFields.push_back(field.toStdString());
        return rejected;
    }
    if (merged->content.isEmpty()) return rejected;
    const std::optional<MergedMember> inspected =
        inspectMergedMember(base.kind, merged->content, uuidFromKey(key));
    if (!inspected) return rejected;
    if (!inspected->valueIssue.empty()) {
        // A conflict of this entity, not an anonymous candidate failure: a
        // whole-object choice of either side resolves it.
        rejected.reason = "combined field changes violate a value rule: " + inspected->valueIssue;
        return rejected;
    }
    ModelRecord record = target;
    record.payload = bytesFromQByteArray(merged->content);
    record.references = inspected->references;
    return MergeResolution{std::move(record), {}};
}

// Caller selections of one hydraulic merge and their consumption. Shared by
// every callback of that merge; the base merges of a criss-cross history get
// their own EMPTY state (see configureBaseMerge below).
struct HydraulicSelectionState {
    std::map<Key, QMap<QString, bool>> choices;
    std::map<Key, MergeChoiceSide> objectChoices;
    std::set<Key> consumed;
    std::set<Key> consumedObjects;
};

void configureHydraulicMerge(MergeOptions& options,
                             const std::shared_ptr<HydraulicSelectionState>& state,
                             const DomainMergeResolver& domainResolver) {
    options.chooseConflict = [state](const MergeConflict& conflict)
        -> std::optional<MergeChoiceSide> {
        const std::map<Key, MergeChoiceSide>::const_iterator choice =
            state->objectChoices.find(conflict.key);
        if (choice == state->objectChoices.end()) return std::nullopt;
        state->consumedObjects.insert(conflict.key);
        return choice->second;
    };
    // The same whole-object choices also apply to a UUID changed on one
    // branch only: restoring a record the other branch deleted, or dropping
    // an addition, resolves conflicts that only the combination creates
    // ("merged record has an invalid reference target <uuid>").
    options.chooseOneSided = options.chooseConflict;
    options.resolve = [state, domainResolver](const Key& key, const ModelRecord& base,
                                              const ModelRecord& targetRecord,
                                              const ModelRecord& sourceRecord) {
        const std::map<Key, QMap<QString, bool>>::const_iterator match = state->choices.find(key);
        const QMap<QString, bool> empty;
        const QMap<QString, bool>& fieldChoices =
            match == state->choices.end() ? empty : match->second;
        if (domainResolver) {
            std::optional<MergeResolution> handled =
                domainResolver(key, base, targetRecord, sourceRecord, fieldChoices);
            if (handled) {
                if (match != state->choices.end()) state->consumed.insert(key);
                return std::move(*handled);
            }
        }
        MergeResolution result = resolveHydraulicRecord(key, base, targetRecord,
                                                        sourceRecord, fieldChoices);
        if (match != state->choices.end()) state->consumed.insert(key);
        return result;
    };
    // Chunks are rebuilt by reconcileHydraulicMembership(); any concurrent
    // chunk difference only needs a placeholder (resolveHydraulicStructure).
    options.resolveStructural = resolveHydraulicStructure;
    options.resolveConcurrentAddition = [](const Key& key, const ModelRecord& targetRecord,
                                            const ModelRecord& sourceRecord) {
        return resolveHydraulicStructure(key, std::nullopt, targetRecord, sourceRecord);
    };
    options.checkSelections = [state]() -> std::optional<std::string> {
        if (state->choices.size() != state->consumed.size())
            return std::string("merge contains unused or inapplicable field choices");
        if (state->objectChoices.size() != state->consumedObjects.size())
            return std::string("merge contains unused or inapplicable object choices");
        return std::nullopt;
    };
    options.reconcileWithBase = [state](
        const MergeCandidate& candidate, const CandidateSetter& set,
        const CandidateReader& ancestorReader, const CandidateReader& targetReader,
        const CandidateReader& sourceReader) {
        return reconcileHydraulicMembership(candidate, set, ancestorReader, targetReader,
                                            sourceReader, state->objectChoices);
    };
    options.validate = annotations::validateAnnotationSnapshot;
}

// Shared canonical hydraulic merge machinery: identical behavior for SHA and
// UUIDv7 revision identities. The selection state lives in a shared_ptr owned
// by the callbacks, so it stays valid while the repository invokes them.
template<typename Callback>
std::invoke_result_t<Callback, const MergeOptions&> mergeHydraulicWithChoices(
        const std::vector<HydraulicFieldChoice>& fields,
        const std::vector<HydraulicObjectChoice>& objects, Callback invoke,
        const std::function<void(MergeOptions&)>& configure,
        const DomainMergeResolver& domainResolver) {
    // Build an immutable lookup before entering the Repository's merge lock.
    // A duplicate (UUID, field) is rejected rather than choosing an arbitrary
    // last-write-wins interpretation of the user's instructions.
    const std::shared_ptr<HydraulicSelectionState> state =
        std::make_shared<HydraulicSelectionState>();
    for (const HydraulicFieldChoice& choice : fields) {
        if (choice.entityUuid.isNull() || choice.field.isEmpty())
            throw StorageError(StorageErrorKind::InvalidInput, "merge choice needs a non-null UUID and field name");
        const Key key = keyFromUuid(choice.entityUuid);
        QMap<QString, bool>& perEntity = state->choices[key];
        if (perEntity.contains(choice.field))
            throw StorageError(StorageErrorKind::InvalidInput, "duplicate merge choice: " + choice.field.toStdString());
        perEntity.insert(choice.field, choice.side == HydraulicMergeSide::Source);
    }
    for (const HydraulicObjectChoice& choice : objects) {
        if (choice.entityUuid.isNull())
            throw StorageError(StorageErrorKind::InvalidInput, "merge object choice needs a non-null UUID");
        const Key key = keyFromUuid(choice.entityUuid);
        if (state->choices.contains(key))
            throw StorageError(StorageErrorKind::InvalidInput, "cannot select both object and fields for one UUID");
        if (!state->objectChoices.emplace(key, choice.side == HydraulicMergeSide::Source
                                            ? MergeChoiceSide::Source : MergeChoiceSide::Target).second)
            throw StorageError(StorageErrorKind::InvalidInput, "duplicate merge object choice");
    }
    MergeOptions options;
    configureHydraulicMerge(options, state, domainResolver);
    // Criss-cross histories: the ancestors are merged into a virtual base with
    // the same domain rules (including the configured annotation rules) but
    // an EMPTY selection state, since a selection answers a conflict of the
    // tips. Nested criss-crosses reuse this configuration.
    options.configureBaseMerge = [domainResolver, configure](MergeOptions& base) {
        configureHydraulicMerge(base, std::make_shared<HydraulicSelectionState>(), domainResolver);
        if (configure) configure(base);
    };
    if (configure) configure(options);
    return invoke(options);
}


MergeResult mergeHydraulicBranches(Repository& repository, const ProjectId& project,
                                       std::string_view target, std::string_view source,
                                       const HydraulicMergeSelections& selections,
                                       const CommitMetadata& metadata,
                                       const std::function<void(MergeOptions&)>& configure,
                                       const DomainMergeResolver& domainResolver) {
    validateCommitMetadata(metadata);
    return mergeHydraulicWithChoices(selections.fields, selections.objects,
        [&](const MergeOptions& options) {
            MergeOptions run = options;
            run.dryRun = selections.dryRun;
            run.sourceRevision = selections.sourceRevision;
            return repository.mergeBranches(project, target, source, metadata,
                selections.expectedTargetHead, selections.expectedSourceHead, run);
        }, configure, domainResolver);
}

std::vector<HydraulicMergePreviewEntity> describeHydraulicMergePreview(const MergeResult& result) {
    // Persisted kind -> (MODEL type name, field-merge kind name).
    std::map<std::uint16_t, std::pair<QString, QString>> kinds;
    {
        static const std::array<const char*, collectionCount> fieldKinds = {
            "hydraulic.pipe_material", "hydraulic.pattern_time", "hydraulic.curve_tank_volume",
            "hydraulic.curve_pump_head", "hydraulic.curve_pump_efficiency",
            "hydraulic.curve_valve_headloss", "hydraulic.curve_valve_characteristic",
            "hydraulic.curve_generic", "hydraulic.reservoir", "hydraulic.junction",
            "hydraulic.tank", "hydraulic.demand_point", "hydraulic.pipe",
            "hydraulic.pump", "hydraulic.valve", "hydraulic.control_simple",
            "hydraulic.control_rule"
        };
        std::size_t index = 0;
#define PREVIEW_KIND(name, type, kind) \
        kinds.emplace(static_cast<std::uint16_t>(kind), \
                      std::make_pair(QStringLiteral(#type), QString::fromLatin1(fieldKinds[index++])));
        AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(PREVIEW_KIND)
#undef PREVIEW_KIND
        kinds.emplace(hydraulicDistributionNetworkKind,
                      std::make_pair(QStringLiteral("NetworkHydraulicDistribution"),
                                     QStringLiteral("hydraulic.network_root")));
        kinds.emplace(annotations::annotationMemberKind,
                      std::make_pair(QStringLiteral("MapAnnotation"), QStringLiteral("map.annotation")));
    }
    std::map<Key, const MergeConflict*> conflicts;
    for (const MergeConflict& conflict : result.conflicts)
        if (conflict.key != Key{}) conflicts.emplace(conflict.key, &conflict);
    // Canonical image of one side: the root settings image for a network
    // root, the stored canonical payload for everything else.
    const std::function<QByteArray(const std::optional<ModelRecord>&)> image =
        [](const std::optional<ModelRecord>& record) -> QByteArray {
            if (!record) return QByteArray();
            if (record->kind == hydraulicDistributionNetworkKind) {
                const Manifest manifest = decodeManifest(qByteArrayFromBytes(record->payload));
                return aowis::model::hydraulicDistributionRootImage(manifest.metadata);
            }
            return qByteArrayFromBytes(record->payload);
        };
    std::vector<HydraulicMergePreviewEntity> entities;
    for (const MergeRecordDifference& difference : result.differences) {
        const std::optional<ModelRecord>* sides[] = {
            &difference.result, &difference.target, &difference.source, &difference.base};
        std::optional<std::uint16_t> kind;
        for (const std::optional<ModelRecord>* side : sides)
            if (*side) { kind = (*side)->kind; break; }
        if (!kind) continue;
        const std::map<std::uint16_t, std::pair<QString, QString>>::const_iterator known =
            kinds.find(*kind);
        if (known == kinds.end()) continue; // chunks, annotation layers: storage records
        HydraulicMergePreviewEntity entity;
        entity.entityUuid = uuidFromKey(difference.key);
        entity.type = known->second.first;
        const QString& fieldKind = known->second.second;
        // A side whose record has another kind (never expected) is not diffed.
        const std::function<QByteArray(const std::optional<ModelRecord>&)> sameKindImage =
            [&image, &kind](const std::optional<ModelRecord>& record) -> QByteArray {
                if (!record || record->kind != *kind) return QByteArray();
                return image(record);
            };
        entity.baseImage = sameKindImage(difference.base);
        entity.targetImage = sameKindImage(difference.target);
        entity.sourceImage = sameKindImage(difference.source);
        entity.resultImage = sameKindImage(difference.result);
        const std::function<HydraulicChangeKind(const QByteArray&, QStringList&)> compare =
            [&entity, &fieldKind](const QByteArray& after, QStringList& fields) {
                if (entity.baseImage.isEmpty() && after.isEmpty()) return HydraulicChangeKind::Unchanged;
                if (entity.baseImage.isEmpty()) return HydraulicChangeKind::Created;
                if (after.isEmpty()) return HydraulicChangeKind::Deleted;
                if (after == entity.baseImage) return HydraulicChangeKind::Unchanged;
                fields = aowis::model::changedModelFields(entity.entityUuid, fieldKind,
                                                          entity.baseImage, after).value_or(QStringList());
                return HydraulicChangeKind::Updated;
            };
        entity.target = compare(entity.targetImage, entity.targetFields);
        entity.source = compare(entity.sourceImage, entity.sourceFields);
        entity.result = compare(entity.resultImage, entity.resultFields);
        const std::map<Key, const MergeConflict*>::const_iterator conflict =
            conflicts.find(difference.key);
        // Storage-only changes (a root whose membership changed but whose
        // settings did not) are not entity changes.
        if (entity.target == HydraulicChangeKind::Unchanged &&
            entity.source == HydraulicChangeKind::Unchanged &&
            entity.result == HydraulicChangeKind::Unchanged && conflict == conflicts.end())
            continue;
        if (conflict != conflicts.end()) {
            entity.conflict = conflict->second->reason;
            const std::string prefix = "conflicting model fields: ";
            if (entity.conflict.rfind(prefix, 0) == 0) {
                for (const QString& field : QString::fromStdString(entity.conflict.substr(prefix.size()))
                         .split(QStringLiteral(", "), Qt::SkipEmptyParts))
                    entity.conflictingFields.append(field);
            }
        }
        entities.push_back(std::move(entity));
    }
    return entities;
}

std::optional<QList<QUuid>> listHydraulicEntityIdsAtRevisionLimited(
    Repository& repository, const ProjectId& project, const RevisionId& revisionId,
    const QUuid& networkUuid, HydraulicEntityType type, std::size_t maxCount) {
    const std::size_t index = static_cast<std::size_t>(type);
    if (index >= collectionCount)
        throw StorageError(StorageErrorKind::InvalidInput, "unknown hydraulic entity collection");
    const std::optional<ModelRecord> root =
        repository.getModelAtRevision(project, revisionId, keyFromUuid(networkUuid));
    if (!root || root->kind != hydraulicDistributionNetworkKind) return std::nullopt;
    Manifest manifest = decodeManifest(qByteArrayFromBytes(root->payload));
    if (manifest.metadata.uuid != networkUuid)
        throw StorageError(StorageErrorKind::Corruption, "hydraulic distribution network root UUID mismatch");
    checkRoot(manifest, *root);
    loadMembersAtRevision(repository, project, revisionId, manifest, index, maxCount);
    return manifest.members[index];
}

std::optional<HydraulicEntity> loadHydraulicEntityAtRevision(
    Repository& repository, const ProjectId& project, const RevisionId& revisionId,
    const QUuid& networkUuid, const QUuid& entityUuid) {
    if (networkUuid.isNull() || entityUuid.isNull() || networkUuid == entityUuid)
        return std::nullopt;
    if (!ownerChunkAtRevision(repository, project, revisionId, networkUuid, keyFromUuid(entityUuid)))
        return std::nullopt;
    const std::optional<ModelRecord> record =
        repository.getModelAtRevision(project, revisionId, keyFromUuid(entityUuid));
    if (!record) throw StorageError(StorageErrorKind::Corruption, "owned hydraulic entity payload is missing");
    std::optional<HydraulicEntity> decoded;
    switch (record->kind) {
#define LOAD_ONE_COLLECTION(name, type, kind) \
    case static_cast<std::uint16_t>(kind): { \
        QString error; \
        std::optional<type> item = ModelCodec<type>::decode(qByteArrayFromBytes(record->payload), &error); \
        if (!item || item->uuid != entityUuid) \
            throw StorageError(StorageErrorKind::Corruption, "invalid hydraulic entity payload: " + error.toStdString()); \
        decoded.emplace(std::move(*item)); \
        break; \
    }
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(LOAD_ONE_COLLECTION)
#undef LOAD_ONE_COLLECTION
    default:
        throw StorageError(StorageErrorKind::Corruption, "owned hydraulic entity has unknown storage kind");
    }
    return decoded;
}

std::optional<NetworkHydraulicDistribution> loadHydraulicDistributionNetworkAtRevision(
    Repository& repository, const ProjectId& project, const RevisionId& revisionId,
    const QUuid& networkUuid) {
    const std::optional<ModelRecord> root =
        repository.getModelAtRevision(project, revisionId, keyFromUuid(networkUuid));
    if (!root || root->kind != hydraulicDistributionNetworkKind) return std::nullopt;
    Manifest manifest = decodeManifest(qByteArrayFromBytes(root->payload));
    if (manifest.metadata.uuid != networkUuid)
        throw StorageError(StorageErrorKind::Corruption, "hydraulic distribution network root UUID mismatch");
    checkRoot(manifest, *root);
    loadMembersAtRevision(repository, project, revisionId, manifest);
    const std::set<Key> members = memberKeys(manifest);
    NetworkHydraulicDistribution network = std::move(manifest.metadata);
    DependencyIndex storedReferences;
    std::size_t ordinal = 0;
#define RESTORE_COLLECTION(name, type, kind) \
    restoreEntities(repository, project, revisionId, manifest.members[ordinal], \
                      static_cast<std::uint16_t>(kind), network.name, storedReferences); \
    ++ordinal;
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(RESTORE_COLLECTION)
#undef RESTORE_COLLECTION
    const aowis::dvmdb::HydraulicDependencyValidation validated =
        aowis::dvmdb::validateHydraulicDistributionNetworkWithDependencies(network);
    if (!validated.report.valid())
        throw StorageError(StorageErrorKind::Corruption,
                           "loaded network invalid: " + validated.report.summary().toStdString());
    const DependencyIndex canonicalReferences = indexedDependencies(validated.dependencies, members);
    std::sort(storedReferences.begin(), storedReferences.end());
    storedReferences.erase(std::unique(storedReferences.begin(), storedReferences.end()),
                           storedReferences.end());
    if (storedReferences != canonicalReferences)
        throw StorageError(StorageErrorKind::Corruption,
                           "stored hydraulic references differ from canonical model payload");
    return network;
}

RevisionId saveHydraulicDistributionNetwork(Repository& repository, const ProjectId& project,
                                  std::string_view branch, const NetworkHydraulicDistribution& network,
                                  const RevisionId& expectedHead,
                                  const CommitMetadata& metadata) {
    validateCommitMetadata(metadata);
    if (network.uuid.isNull())
        throw StorageError(StorageErrorKind::InvalidInput, "hydraulic distribution network UUID is null");
    // Pin one immutable starting point. Native commitModel() rechecks the
    // expected HEAD under the writer lock before publishing any new revision.
    if (repository.head(project, branch) != expectedHead)
        throw StorageError(StorageErrorKind::Conflict, "branch head changed since hydraulic save was prepared");
    const std::optional<Bytes> startingBytes = repository.readRevision(project, expectedHead);
    if (!startingBytes) throw StorageError(StorageErrorKind::NotFound, "revision UUID not found");
    const RevisionRecord starting = decodeRevisionRecord(*startingBytes);
    if (!starting.modelIndexed && starting.root != Hash{})
        throw StorageError(StorageErrorKind::InvalidInput, "cannot save a hydraulic distribution network to a populated raw branch");
    Manifest next = manifestFor(network);
    const std::set<Key> newMembers = memberKeys(next);
    const aowis::dvmdb::HydraulicDependencyValidation validated =
        aowis::dvmdb::validateHydraulicDistributionNetworkWithDependencies(network);
    if (!validated.report.valid())
        throw StorageError(StorageErrorKind::InvalidInput,
                           "invalid hydraulic distribution network: " + validated.report.summary().toStdString());
    const DependencyIndex references = indexedDependencies(validated.dependencies, newMembers);
    const Key networkKey = keyFromUuid(network.uuid);
    std::optional<ModelRecord> currentRoot;
    if (starting.modelIndexed)
        currentRoot = repository.getModelAtRevision(project, expectedHead, networkKey);
    std::set<Key> oldMembers;
    if (currentRoot) {
        if (currentRoot->kind != hydraulicDistributionNetworkKind)
            throw StorageError(StorageErrorKind::Conflict, "network UUID already used by another entity");
        Manifest previous = decodeManifest(qByteArrayFromBytes(currentRoot->payload));
        if (previous.metadata.uuid != network.uuid)
            throw StorageError(StorageErrorKind::Corruption, "network root identity mismatch");
        checkRoot(previous, *currentRoot);
        loadMembersAtRevision(repository, project, expectedHead, previous);
        oldMembers = memberKeys(previous);
    }
    for (const Key& key : newMembers) {
        if (starting.modelIndexed && !oldMembers.contains(key) &&
            repository.getModelAtRevision(project, expectedHead, key))
            throw StorageError(StorageErrorKind::Conflict, "hydraulic entity UUID already exists outside network");
    }
    std::vector<ModelChange> changes;
    changes.reserve(newMembers.size() + oldMembers.size() + 1);
#define APPEND_COLLECTION(name, type, kind) \
    addEntities(network.name, static_cast<std::uint16_t>(kind), references, changes);
    AOWIS_DVMDB_HYDRAULIC_COLLECTIONS(APPEND_COLLECTION)
#undef APPEND_COLLECTION
    for (const Key& key : oldMembers)
        if (!newMembers.contains(key)) changes.push_back(ModelChange{key, std::nullopt});
    buildChunks(next, changes);
    if (currentRoot) {
        const Manifest previous = decodeManifest(qByteArrayFromBytes(currentRoot->payload));
        const std::vector<Key> newChunks = chunkKeys(next);
        for (const Key& oldChunk : chunkKeys(previous))
            if (!std::binary_search(newChunks.begin(), newChunks.end(), oldChunk))
                changes.push_back(ModelChange{oldChunk, std::nullopt});
    }
    ModelRecord root;
    root.kind = hydraulicDistributionNetworkKind;
    root.payload = bytesFromQByteArray(encodeManifest(next));
    root.references = chunkKeys(next);
    changes.push_back(ModelChange{networkKey, std::move(root)});
    // A distribution network and its deterministic annotation layer must first
    // become visible in the SAME immutable revision. An orphan network root is
    // never a valid engineering candidate under the native publication guard.
    if (!currentRoot) {
        MapAnnotationLayer layer;
        layer.uuid = annotations::distributionLayerUuid(network.uuid);
        layer.domain = MapAnnotationDomain::Distribution;
        layer.owner_network_uuid = network.uuid;
        std::vector<ModelChange> annotationRecords =
            annotations::fullDraftAnnotationLayerChanges(layer, {});
        changes.insert(changes.end(), std::make_move_iterator(annotationRecords.begin()),
                       std::make_move_iterator(annotationRecords.end()));
    }
    return repository.commitModel(project, branch, std::move(changes), metadata, expectedHead,
                                  false, std::nullopt, annotations::validateAnnotationSnapshot);
}

RevisionId editHydraulicDistributionNetwork(Repository& repository, const ProjectId& project,
                                  std::string_view branch, const QUuid& networkUuid,
                                  const std::vector<HydraulicEntityChange>& changes,
                                  const RevisionId& expectedHead,
                                  const CommitMetadata& metadata,
                                  HydraulicEditDiagnostics* diagnostics) {
    validateCommitMetadata(metadata);
    if (diagnostics) *diagnostics = HydraulicEditDiagnostics{};
    if (networkUuid.isNull())
        throw StorageError(StorageErrorKind::InvalidInput, "hydraulic distribution network UUID is null");
    if (changes.size() > 128)
        throw StorageError(StorageErrorKind::LimitExceeded, "hydraulic edit exceeds 128 changes");
    if (repository.head(project, branch) != expectedHead)
        throw StorageError(StorageErrorKind::Conflict, "branch head changed since edit was prepared");
    // Every fast path validates its entire batch before an indexed commit.
    // Mixed or reference-changing batches fall through to full validation.
    if (!changes.empty()) {
        if (const std::optional<RevisionId> indexed = tryIndexedUuidScalarEdits(
                repository, project, branch, networkUuid, changes, expectedHead, metadata, diagnostics))
            return *indexed;
        if (const std::optional<RevisionId> indexed = tryIndexedUuidPhysicalEdits(
                repository, project, branch, networkUuid, changes, expectedHead, metadata, diagnostics))
            return *indexed;
        if (const std::optional<RevisionId> indexed = tryIndexedUuidCatalogueEdits(
                repository, project, branch, networkUuid, changes, expectedHead, metadata, diagnostics))
            return *indexed;
        if (const std::optional<RevisionId> indexed = tryIndexedUuidPipeRewires(
                repository, project, branch, networkUuid, changes, expectedHead, metadata, diagnostics))
            return *indexed;
        if (const std::optional<RevisionId> indexed = tryIndexedUuidDependentUpdates(
                repository, project, branch, networkUuid, changes, expectedHead, metadata, diagnostics))
            return *indexed;
        if (const std::optional<RevisionId> indexed = tryIndexedUuidMembershipEdits(
                repository, project, branch, networkUuid, changes, expectedHead, metadata, diagnostics))
            return *indexed;
    }
    std::optional<NetworkHydraulicDistribution> network =
        loadHydraulicDistributionNetworkAtRevision(repository, project, expectedHead, networkUuid);
    if (!network) throw StorageError(StorageErrorKind::NotFound, "hydraulic distribution network not found");
    const Manifest previous = manifestFor(*network);
    const std::map<Key, std::size_t> owners = collectionOwners(previous);
    std::set<Key> seen;
    const QByteArray before = ModelCodec<NetworkHydraulicDistribution>::encode(*network);
    for (const HydraulicEntityChange& change : changes) {
        const Key key = keyFromUuid(change.uuid);
        if (change.uuid.isNull() || change.uuid == networkUuid || !seen.insert(key).second)
            throw StorageError(StorageErrorKind::InvalidInput, "invalid or duplicate edit UUID");
        const std::map<Key, std::size_t>::const_iterator existing = owners.find(key);
        std::size_t collection = 0;
        if (change.value) {
            if (change.value->valueless_by_exception())
                throw StorageError(StorageErrorKind::InvalidInput, "invalid hydraulic entity variant");
            const QUuid payloadId = std::visit([](const auto& entity) { return entity.uuid; }, *change.value);
            if (payloadId != change.uuid)
                throw StorageError(StorageErrorKind::InvalidInput, "hydraulic payload UUID disagrees with edit UUID");
            collection = change.value->index();
            if (existing != owners.end() && existing->second != collection)
                throw StorageError(StorageErrorKind::InvalidInput, "cannot change hydraulic entity type");
            if (existing == owners.end() &&
                repository.getModelAtRevision(project, expectedHead, key))
                throw StorageError(StorageErrorKind::Conflict, "entity UUID owned outside network");
        } else {
            if (existing == owners.end())
                throw StorageError(StorageErrorKind::InvalidInput, "cannot delete an unowned entity");
            collection = existing->second;
        }
        applyEntityChange(*network, change, collection);
    }
    // The save below checks every hydraulic reference and physical rule.
    // No-op edits still verify the pinned HEAD, without creating a revision.
    if (ModelCodec<NetworkHydraulicDistribution>::encode(*network) == before) {
        if (repository.head(project, branch) != expectedHead)
            throw StorageError(StorageErrorKind::Conflict, "branch head changed during hydraulic edit");
        return expectedHead;
    }
    return saveHydraulicDistributionNetwork(repository, project, branch, *network, expectedHead, metadata);
}

} // namespace aowis::dvmdb::hydraulic
