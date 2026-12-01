/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// CatalogueIndex.h
//
// Lookups derived from all device type records - base and extended - built at runtime. This replaces the
// tables the generator used to derive at build time, so records added at runtime are treated the same as base
// records. Built by DeviceTypeRecords when its generation changes; an index is never changed once built, so
// a reader holding one needs no lock.
//
// - Identification candidates for each address (records that aren't probe-only and whose policy is ENABLED), in
//   identification order: descending identPriority, then descending detection strength (the number of bits the
//   detection compares - so a record that compares nothing is tried last, and one whose detection can't be used is
//   after that), then extended records (in the order added) before base records (in catalogue order).
// - Reserved addresses: addresses that a record identifies by address, or claims (policy DISABLED_CLAIM) - used
//   to keep re-addressable devices off them. Hook-blocked addresses: those a DISABLED_CLAIM record claims (the
//   identification hook isn't run there). A DISABLED record reserves nothing.
// - Scan priority lists, from each record's scanPriority (as the generator built them).
// - Identification slots: a type limited to some multiplexer slots (DevMan typeSettings "identSlots") is a candidate,
//   and reserves or claims its addresses, only on those slots. The address-only lookups ignore the limit (as if on
//   every slot); the lookups that take a slot apply it.
// - Hardware type ID -> device type index (extended records first).
//
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#pragma once

#include <stdint.h>
#include <vector>
#include <algorithm>
#include <string.h>
#include "RaftUtils.h"
#include "DeviceTypeRecord.h"
#include "RaftDeviceConsts.h"

class CatalogueIndex
{
public:
    // Addresses covered (7-bit I2C addresses up to 0x77) and the range scanned by the last scan list
    static constexpr uint32_t MAX_ADDR = 0x77;
    static constexpr uint32_t MIN_SCAN_ADDR = 0x04;
    static constexpr uint32_t NUM_SCAN_PRIORITY_LEVELS = 3;

    /// @brief Build the index
    /// @param generation generation of the records it is built from
    /// @param numBase number of base records (indexes 0 .. numBase-1)
    /// @param numExtended number of extended records (indexes numBase ..)
    /// @param getRecord function returning the record for an index
    /// @param getPolicy function returning the policy for an index (DeviceTypeRecord::POLICY_...)
    /// @param getStrength function returning the detection strength for an index (DeviceTypeGrammar::detectionStrength)
    /// @param getScanPriority function returning the scan priority for an index (the record's, unless set for the type)
    template <typename GetRecord, typename GetPolicy, typename GetStrength, typename GetScanPriority>
    void build(uint32_t generation, uint32_t numBase, uint32_t numExtended, GetRecord getRecord, GetPolicy getPolicy,
                GetStrength getStrength, GetScanPriority getScanPriority)
    {
        build(generation, numBase, numExtended, getRecord, getPolicy, getStrength, getScanPriority,
                [](DeviceTypeIndexType) { return (uint64_t)0; });
    }

    /// @brief Build the index, with identification slots
    /// @param getIdentSlots function returning the slots a type is identified on for an index, as a bit mask (bit n
    ///        for slot n, slot 0 the main bus), or 0 for every slot
    template <typename GetRecord, typename GetPolicy, typename GetStrength, typename GetScanPriority,
                typename GetIdentSlots>
    void build(uint32_t generation, uint32_t numBase, uint32_t numExtended, GetRecord getRecord, GetPolicy getPolicy,
                GetStrength getStrength, GetScanPriority getScanPriority, GetIdentSlots getIdentSlots)
    {
        _generation = generation;
        _slotLimits.clear();
        memset(_slotLimitedBits, 0, sizeof(_slotLimitedBits));

        // Records in candidate order before identPriority is applied: extended (as added), then base
        std::vector<DeviceTypeIndexType> order;
        order.reserve(numBase + numExtended);
        for (uint32_t i = 0; i < numExtended; i++)
            order.push_back(numBase + i);
        for (uint32_t i = 0; i < numBase; i++)
            order.push_back(i);

        // Pass 1: the (address, record) pairs in candidate order, scan priority sets and hardware type IDs
        struct AddrRec
        {
            uint8_t addr;
            DeviceTypeIndexType idx;
        };
        std::vector<AddrRec> addrRecs;
        addrRecs.reserve(numBase + numExtended + 32);
        bool inScanSet[NUM_SCAN_PRIORITY_LEVELS][MAX_ADDR + 1] = {};
        uint16_t countByAddr[MAX_ADDR + 1] = {};
        std::vector<int32_t> strength(numBase + numExtended, 0);
        _hwTypeIds.clear();
        _claimOnly.clear();
        memset(_reservedBits, 0, sizeof(_reservedBits));
        memset(_hookBlockedBits, 0, sizeof(_hookBlockedBits));
        std::vector<int> addrList;
        for (DeviceTypeIndexType idx : order)
        {
            const DeviceTypeRecord* pRec = getRecord(idx);
            if (!pRec)
                continue;
            if (pRec->hasHwTypeId())
                _hwTypeIds.push_back({pRec->hwTypeId, idx});
            if (pRec->isProbeOnly() || !pRec->addresses || !pRec->addresses[0])
                continue;
            uint8_t policy = getPolicy(idx);
            if (policy == DeviceTypeRecord::POLICY_DISABLED)
                continue;
            parseAddresses(pRec->addresses, addrList);
            uint64_t identSlots = getIdentSlots(idx);
            if (identSlots != 0)
            {
                _slotLimits.push_back({idx, identSlots});
                for (int addr : addrList)
                    setBit(_slotLimitedBits, addr);
            }
            if (policy == DeviceTypeRecord::POLICY_DISABLED_CLAIM)
            {
                // Not a candidate, but the address stays claimed
                for (int addr : addrList)
                {
                    _claimOnly.push_back({(uint8_t)addr, idx});
                    setBit(_reservedBits, addr);
                    setBit(_hookBlockedBits, addr);
                }
                continue;
            }
            strength[idx] = getStrength(idx);
            for (int addr : addrList)
            {
                addrRecs.push_back({(uint8_t)addr, idx});
                countByAddr[addr]++;
                setBit(_reservedBits, addr);
            }
            uint8_t scanPriority = getScanPriority(idx);
            if (scanPriority != DeviceTypeRecord::SCAN_PRIORITY_NONE)
            {
                uint32_t level = scanPriority < NUM_SCAN_PRIORITY_LEVELS ? scanPriority : NUM_SCAN_PRIORITY_LEVELS - 1;
                for (uint32_t i = 0; i < addrList.size(); i++)
                {
                    // High priority: the first (primary) address in list 0, the others in list 1
                    uint32_t addrLevel = (level == 0) && (i > 0) ? 1 : level;
                    inScanSet[addrLevel][addrList[i]] = true;
                }
            }
        }

        // Pass 2: candidates in CSR form (a counting sort, which keeps the record order for each address)
        _candStart.assign(MAX_ADDR + 2, 0);
        for (uint32_t addr = 0; addr <= MAX_ADDR; addr++)
            _candStart[addr + 1] = _candStart[addr] + countByAddr[addr];
        _candidates.assign(addrRecs.size(), 0);
        std::vector<uint16_t> fillPos(_candStart.begin(), _candStart.end() - 1);
        for (const AddrRec& addrRec : addrRecs)
            _candidates[fillPos[addrRec.addr]++] = addrRec.idx;

        // Identification order: descending identPriority, then descending detection strength (a stable sort keeps
        // the record order otherwise)
        for (uint32_t addr = 0; addr <= MAX_ADDR; addr++)
        {
            std::stable_sort(_candidates.begin() + _candStart[addr], _candidates.begin() + _candStart[addr + 1],
                    [&getRecord, &strength](DeviceTypeIndexType a, DeviceTypeIndexType b) {
                        int8_t priA = getRecord(a)->identPriority, priB = getRecord(b)->identPriority;
                        if (priA != priB)
                            return priA > priB;
                        return strength[a] > strength[b];
                    });
        }

        // Scan lists: each level's addresses not in a higher level, in address order. The last level holds every
        // scanned address not in a higher level
        _scanLists.assign(NUM_SCAN_PRIORITY_LEVELS, std::vector<uint8_t>());
        for (uint32_t level = 0; level < NUM_SCAN_PRIORITY_LEVELS; level++)
        {
            bool isLast = level == NUM_SCAN_PRIORITY_LEVELS - 1;
            for (uint32_t addr = isLast ? MIN_SCAN_ADDR : 0; addr <= MAX_ADDR; addr++)
            {
                if (!isLast && !inScanSet[level][addr])
                    continue;
                bool inHigher = false;
                for (uint32_t higher = 0; higher < level; higher++)
                    inHigher = inHigher || inScanSet[higher][addr];
                if (!inHigher)
                    _scanLists[level].push_back(addr);
            }
            _scanLists[level].shrink_to_fit();
        }

        // Hardware type IDs sorted by ID (stable, so extended records come first for the same ID). The strings are
        // the records' own, which are never changed or freed while the firmware runs
        std::stable_sort(_hwTypeIds.begin(), _hwTypeIds.end(), [](const HwTypeIdEntry& a, const HwTypeIdEntry& b) {
            return strcmp(a.hwTypeId, b.hwTypeId) < 0;
        });
        _hwTypeIds.shrink_to_fit();
    }

    /// @brief Generation of the records the index was built from
    uint32_t getGeneration() const
    {
        return _generation;
    }

    /// @brief Identification candidates for an address, in identification order
    /// @param addr address (without slot)
    /// @param count (out) number of candidates
    /// @return pointer to the candidates (valid while the index exists), or nullptr if there are none
    const DeviceTypeIndexType* getIdentCandidates(uint32_t addr, uint32_t& count) const
    {
        count = 0;
        if (addr > MAX_ADDR)
            return nullptr;
        count = _candStart[addr + 1] - _candStart[addr];
        return count > 0 ? &_candidates[_candStart[addr]] : nullptr;
    }

    /// @brief Check whether a record identifies or claims a device at this address (re-addressable devices keep off
    ///        it)
    bool isAddrReserved(uint32_t addr) const
    {
        return getBit(_reservedBits, addr);
    }

    /// @brief Check whether the identification hook must not be run at an address (a DISABLED_CLAIM record claims it)
    bool isAddrHookBlocked(uint32_t addr) const
    {
        return getBit(_hookBlockedBits, addr);
    }

    /// @brief Append the records that claim an address without being candidates (policy DISABLED_CLAIM)
    void appendClaimOnly(uint32_t addr, std::vector<DeviceTypeIndexType>& indexes) const
    {
        for (const ClaimEntry& entry : _claimOnly)
            if (entry.addr == addr)
                indexes.push_back(entry.idx);
    }

    /// @brief Check whether a type is identified on a slot (its identification slots, if limited, include it)
    /// @param idx device type index
    /// @param slotNum slot number (0 the main bus)
    bool isIdentOnSlot(DeviceTypeIndexType idx, uint32_t slotNum) const
    {
        for (const SlotLimit& limit : _slotLimits)
            if (limit.idx == idx)
                return (slotNum < 64) && ((limit.slots & (1ull << slotNum)) != 0);
        return true;
    }

    /// @brief Identification candidates for an address on a slot, in identification order (types limited to other
    ///        slots left out)
    /// @param addr address (without slot)
    /// @param slotNum slot number (0 the main bus)
    /// @param candidates (out) candidates
    void getIdentCandidates(uint32_t addr, uint32_t slotNum, std::vector<DeviceTypeIndexType>& candidates) const
    {
        candidates.clear();
        uint32_t count = 0;
        const DeviceTypeIndexType* pCands = getIdentCandidates(addr, count);
        for (uint32_t i = 0; i < count; i++)
            if (!getBit(_slotLimitedBits, addr) || isIdentOnSlot(pCands[i], slotNum))
                candidates.push_back(pCands[i]);
    }

    /// @brief Append the records that claim an address on a slot without being candidates (policy DISABLED_CLAIM)
    void appendClaimOnly(uint32_t addr, uint32_t slotNum, std::vector<DeviceTypeIndexType>& indexes) const
    {
        for (const ClaimEntry& entry : _claimOnly)
            if ((entry.addr == addr) && isIdentOnSlot(entry.idx, slotNum))
                indexes.push_back(entry.idx);
    }

    /// @brief Check whether a record identifies or claims a device at this address on a slot
    bool isAddrReserved(uint32_t addr, uint32_t slotNum) const
    {
        if (!getBit(_slotLimitedBits, addr))
            return isAddrReserved(addr);
        uint32_t count = 0;
        const DeviceTypeIndexType* pCands = getIdentCandidates(addr, count);
        for (uint32_t i = 0; i < count; i++)
            if (isIdentOnSlot(pCands[i], slotNum))
                return true;
        for (const ClaimEntry& entry : _claimOnly)
            if ((entry.addr == addr) && isIdentOnSlot(entry.idx, slotNum))
                return true;
        return false;
    }

    /// @brief Check whether the identification hook must not be run at an address on a slot
    bool isAddrHookBlocked(uint32_t addr, uint32_t slotNum) const
    {
        if (!getBit(_slotLimitedBits, addr))
            return isAddrHookBlocked(addr);
        for (const ClaimEntry& entry : _claimOnly)
            if ((entry.addr == addr) && isIdentOnSlot(entry.idx, slotNum))
                return true;
        return false;
    }

    /// @brief Scan priority lists (list 0 is scanned most often)
    const std::vector<std::vector<uint8_t>>& getScanLists() const
    {
        return _scanLists;
    }

    /// @brief Find the record with a hardware type ID
    /// @param hwTypeId hardware type ID, "<scheme>:<value>" (matched exactly)
    /// @param deviceTypeIndex (out) device type index
    /// @return true if found
    bool findByHwTypeId(const char* hwTypeId, DeviceTypeIndexType& deviceTypeIndex) const
    {
        if (!hwTypeId)
            return false;
        auto it = std::lower_bound(_hwTypeIds.begin(), _hwTypeIds.end(), hwTypeId,
                [](const HwTypeIdEntry& entry, const char* id) { return strcmp(entry.hwTypeId, id) < 0; });
        if ((it == _hwTypeIds.end()) || (strcmp(it->hwTypeId, hwTypeId) != 0))
            return false;
        deviceTypeIndex = it->deviceTypeIndex;
        return true;
    }

    /// @brief Approximate bytes used by the index
    uint32_t getBytesUsed() const
    {
        uint32_t bytes = sizeof(*this) + _candStart.capacity() * sizeof(uint16_t) +
                _candidates.capacity() * sizeof(DeviceTypeIndexType) + _hwTypeIds.capacity() * sizeof(HwTypeIdEntry) +
                _claimOnly.capacity() * sizeof(ClaimEntry) + _slotLimits.capacity() * sizeof(SlotLimit);
        for (const auto& list : _scanLists)
            bytes += sizeof(list) + list.capacity();
        return bytes;
    }

    /// @brief Parse a record's address string ("0x10", "0x10-0x17", "0x48,0x49") into addresses up to MAX_ADDR
    static void parseAddresses(const char* pAddresses, std::vector<int>& addrList)
    {
        std::vector<int> parsed;
        Raft::parseIntList(pAddresses, parsed, ",", "-", MAX_ADDR + 1);
        addrList.clear();
        for (int addr : parsed)
        {
            if ((addr >= 0) && (addr <= (int)MAX_ADDR))
                addrList.push_back(addr);
        }
    }

private:
    uint32_t _generation = 0;

    // Candidates in CSR form: the candidates for address a are _candidates[_candStart[a] .. _candStart[a+1])
    std::vector<uint16_t> _candStart;
    std::vector<DeviceTypeIndexType> _candidates;

    // Scan priority lists
    std::vector<std::vector<uint8_t>> _scanLists;

    // Hardware type ID -> device type index, sorted by ID
    struct HwTypeIdEntry
    {
        const char* hwTypeId;
        DeviceTypeIndexType deviceTypeIndex;
    };
    std::vector<HwTypeIdEntry> _hwTypeIds;

    // Records that claim an address without being candidates, and address bitmaps
    struct ClaimEntry
    {
        uint8_t addr;
        DeviceTypeIndexType idx;
    };
    std::vector<ClaimEntry> _claimOnly;
    static constexpr uint32_t ADDR_BITMAP_WORDS = (MAX_ADDR + 32) / 32;
    uint32_t _reservedBits[ADDR_BITMAP_WORDS] = {};
    uint32_t _hookBlockedBits[ADDR_BITMAP_WORDS] = {};

    // Types identified only on some slots (few, so a list), and the addresses such a type has
    struct SlotLimit
    {
        DeviceTypeIndexType idx;
        uint64_t slots;
    };
    std::vector<SlotLimit> _slotLimits;
    uint32_t _slotLimitedBits[ADDR_BITMAP_WORDS] = {};
    static void setBit(uint32_t* pBits, uint32_t addr)
    {
        pBits[addr / 32] |= 1u << (addr % 32);
    }
    static bool getBit(const uint32_t* pBits, uint32_t addr)
    {
        return (addr <= MAX_ADDR) && ((pBits[addr / 32] & (1u << (addr % 32))) != 0);
    }
};
