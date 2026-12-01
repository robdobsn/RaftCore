/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// Catalogue index tests
//
// 1. For the base records (compiled from the catalogue), the runtime-built address map and scan lists equal
//    what the generator used to derive at build time. The expected result is produced from the same catalogue
//    by scripts/tests/reference_catalogue_index.py (the old generator algorithm) and passed as argv[1].
// 2. Extended records are first-class: their scanPriority is honoured (not forced into list 0), they are
//    identification candidates (before base records), identPriority orders candidates, probe-only records are
//    not candidates, and hardware type IDs are looked up. The index is rebuilt when the generation changes and
//    an index already held is unchanged.
// 3. Identification slots (typeSettings identSlots): a type limited to some slots is a candidate, reserves its
//    addresses and claims them only on those slots; the address-only lookups are unchanged.
//
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <chrono>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "testhdr.h"
#include "ArduinoWString.h"
#include "RaftJson.h"
#include "DeviceTypeRecords.h"

static DeviceTypeRecordDynamic makeRecord(const char* key, const char* addresses)
{
    return DeviceTypeRecordDynamic(key, addresses, "0x00=0x12", "", R"({"c":"0x00=r2","i":100,"s":1})", 2,
                R"({"name":"Test","resp":{"b":2,"a":[]}})", nullptr);
}

static std::vector<DeviceTypeIndexType> candidates(const DeviceTypeRecords& table, uint32_t addr)
{
    return table.getIdentCandidates(addr);
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Base records match the generator's derived tables
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

static void testMatchesGeneratorTables(const char* expectedPath)
{
    printf("Running testMatchesGeneratorTables (%s)...\n", expectedPath);
    std::ifstream file(expectedPath);
    std::stringstream buf;
    buf << file.rdbuf();
    RaftJson expected(buf.str().c_str());
    TEST_ASSERT(buf.str().length() > 0, "expected index read");

    DeviceTypeRecords table;
    auto startTime = std::chrono::steady_clock::now();
    std::shared_ptr<const CatalogueIndex> pIndex = table.getCatalogueIndex();
    auto buildUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - startTime).count();
    printf("  index for %u base records built in %lld us, %u bytes\n", DeviceTypeRecords::getNumBaseRecords(),
                (long long)buildUs, pIndex->getBytesUsed());

    // Address map
    uint32_t addrMismatches = 0;
    for (uint32_t addr = 0; addr <= CatalogueIndex::MAX_ADDR; addr++)
    {
        std::vector<String> expectedIdxStrs;
        expected.getArrayElems(("addrMap/" + std::to_string(addr)).c_str(), expectedIdxStrs);
        std::vector<DeviceTypeIndexType> actual = candidates(table, addr);
        bool same = actual.size() == expectedIdxStrs.size();
        for (uint32_t i = 0; same && (i < actual.size()); i++)
            same = actual[i] == (DeviceTypeIndexType)expectedIdxStrs[i].toInt();
        if (!same)
        {
            addrMismatches++;
            printf("  address 0x%02x: %u candidates, expected %u\n", addr, (unsigned)actual.size(), (unsigned)expectedIdxStrs.size());
        }
        if (table.isAddrReserved(addr) != (expectedIdxStrs.size() > 0))
            addrMismatches++;
    }
    TEST_ASSERT(addrMismatches == 0, "address map matches the generator's");

    // Scan lists
    std::vector<std::vector<BusElemAddrType>> lists;
    table.getScanPriorityLists(lists);
    std::vector<String> expectedLists;
    expected.getArrayElems("scanLists", expectedLists);
    TEST_ASSERT(lists.size() == expectedLists.size(), "number of scan lists");
    for (uint32_t i = 0; (i < lists.size()) && (i < expectedLists.size()); i++)
    {
        RaftJson listJson(expectedLists[i].c_str());
        std::vector<String> addrs;
        listJson.getArrayElems("", addrs);
        bool same = addrs.size() == lists[i].size();
        for (uint32_t j = 0; same && (j < addrs.size()); j++)
            same = (BusElemAddrType)addrs[j].toInt() == lists[i][j];
        if (!same)
            printf("  scan list %u: %u addresses, expected %u\n", i, (unsigned)lists[i].size(), (unsigned)addrs.size());
        TEST_ASSERT(same, "scan list matches the generator's");
    }
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Extended records
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// An address no base record uses
static uint32_t findFreeAddr(const DeviceTypeRecords& table, uint32_t from)
{
    for (uint32_t addr = from; addr <= CatalogueIndex::MAX_ADDR; addr++)
        if (!table.isAddrReserved(addr))
            return addr;
    return 0;
}

// An address with a base record, and its first candidate
static uint32_t findUsedAddr(const DeviceTypeRecords& table, DeviceTypeIndexType& firstCand)
{
    for (uint32_t addr = 0; addr <= CatalogueIndex::MAX_ADDR; addr++)
    {
        std::vector<DeviceTypeIndexType> cands = candidates(table, addr);
        if (cands.size() > 0)
        {
            firstCand = cands[0];
            return addr;
        }
    }
    return 0;
}

static bool inList(const std::vector<BusElemAddrType>& list, uint32_t addr)
{
    return std::find(list.begin(), list.end(), addr) != list.end();
}

static void testExtendedScanPriority()
{
    printf("Running testExtendedScanPriority...\n");
    DeviceTypeRecords table;
    uint32_t addrA = findFreeAddr(table, 0x08);
    uint32_t addrB = findFreeAddr(table, addrA + 1);
    uint32_t addrC = findFreeAddr(table, addrB + 1);
    TEST_ASSERT(addrA && addrB && addrC, "free addresses");

    // A low priority record is not forced into list 0
    char addrsLow[16];
    snprintf(addrsLow, sizeof(addrsLow), "0x%02x", addrA);
    DeviceTypeRecordDynamic lowRec = makeRecord("ExtLow", addrsLow);
    lowRec.scanPriority = 2;
    DeviceTypeIndexType idx = 0;
    TEST_ASSERT(table.addRecord(lowRec, idx) == DeviceTypeRecords::AddResult::Added, "low added");

    // A high priority record (the default for extended records): primary address in list 0, others in list 1
    char addrsHigh[24];
    snprintf(addrsHigh, sizeof(addrsHigh), "0x%02x,0x%02x", addrB, addrC);
    TEST_ASSERT(table.addRecord(makeRecord("ExtHigh", addrsHigh), idx) == DeviceTypeRecords::AddResult::Added, "high added");

    std::vector<std::vector<BusElemAddrType>> lists;
    table.getScanPriorityLists(lists);
    TEST_ASSERT(lists.size() == 3, "three lists");
    if (lists.size() == 3)
    {
        TEST_ASSERT(!inList(lists[0], addrA) && !inList(lists[1], addrA) && inList(lists[2], addrA), "low in last list only");
        TEST_ASSERT(inList(lists[0], addrB) && !inList(lists[2], addrB), "high primary in list 0");
        TEST_ASSERT(inList(lists[1], addrC) && !inList(lists[0], addrC) && !inList(lists[2], addrC), "high secondary in list 1");
    }
    TEST_ASSERT(table.isAddrReserved(addrA) && table.isAddrReserved(addrB), "extended addresses reserved");
}

static void testCandidateOrder()
{
    printf("Running testCandidateOrder...\n");
    DeviceTypeRecords table;
    DeviceTypeIndexType baseFirst = 0;
    uint32_t addr = findUsedAddr(table, baseFirst);
    TEST_ASSERT(addr != 0, "address with a base record");
    std::vector<DeviceTypeIndexType> baseCands = candidates(table, addr);
    char addrs[8];
    snprintf(addrs, sizeof(addrs), "0x%02x", addr);

    // An extended record at the address is tried before the base records (as before the index)
    DeviceTypeIndexType extIdx = 0;
    TEST_ASSERT(table.addRecord(makeRecord("ExtSame", addrs), extIdx) == DeviceTypeRecords::AddResult::Added, "added");
    std::vector<DeviceTypeIndexType> cands = candidates(table, addr);
    TEST_ASSERT((cands.size() == baseCands.size() + 1) && (cands[0] == extIdx), "extended record first");

    // identPriority: lower goes after the base records, higher goes first
    DeviceTypeRecordDynamic lowRec = makeRecord("ExtLowIdent", addrs);
    lowRec.identPriority = -1;
    DeviceTypeIndexType lowIdx = 0;
    table.addRecord(lowRec, lowIdx);
    DeviceTypeRecordDynamic highRec = makeRecord("ExtHighIdent", addrs);
    highRec.identPriority = 5;
    DeviceTypeIndexType highIdx = 0;
    table.addRecord(highRec, highIdx);
    cands = candidates(table, addr);
    TEST_ASSERT((cands.size() == baseCands.size() + 3) && (cands.front() == highIdx) && (cands[1] == extIdx) &&
                (cands.back() == lowIdx), "identPriority order");

    // A probe-only record (adopted by an identification hook) is not a candidate and reserves nothing
    uint32_t freeAddr = findFreeAddr(table, 0x08);
    char freeAddrs[8];
    snprintf(freeAddrs, sizeof(freeAddrs), "0x%02x", freeAddr);
    DeviceTypeRecordDynamic probeRec = makeRecord("ExtProbeOnly", freeAddrs);
    probeRec.flags |= DeviceTypeRecord::FLAG_PROBE_ONLY;
    DeviceTypeIndexType probeIdx = 0;
    TEST_ASSERT(table.addRecord(probeRec, probeIdx) == DeviceTypeRecords::AddResult::Added, "probe-only added");
    TEST_ASSERT(candidates(table, freeAddr).empty() && !table.isAddrReserved(freeAddr), "probe-only not a candidate");
}

static void testHwTypeIdAndGeneration()
{
    printf("Running testHwTypeIdAndGeneration...\n");
    DeviceTypeRecords table;
    std::shared_ptr<const CatalogueIndex> pFirst = table.getCatalogueIndex();
    uint32_t gen0 = table.getGeneration();
    TEST_ASSERT(table.getCatalogueIndex() == pFirst, "index reused while the generation is unchanged");

    // Every base record with a hardware type ID (e.g. RSAO records in Axiom's catalogue) is found by it
    uint32_t hwIdMismatches = 0;
    for (uint32_t i = 0; i < DeviceTypeRecords::getNumBaseRecords(); i++)
    {
        const DeviceTypeRecord* pBase = table.getRecord((DeviceTypeIndexType)i);
        DeviceTypeIndexType foundIdx = 0;
        if (pBase && pBase->hasHwTypeId() && (table.getRecordByHwTypeId(pBase->hwTypeId, foundIdx) != pBase))
            hwIdMismatches++;
    }
    TEST_ASSERT(hwIdMismatches == 0, "base records found by hardware type ID");

    // An ID no base record has
    const char* freeHwTypeId = "test:ext-hw-type";
    DeviceTypeIndexType idx = 0;
    TEST_ASSERT(!table.getRecordByHwTypeId(freeHwTypeId, idx) && (idx == DEVICE_TYPE_INDEX_INVALID),
                "unknown hardware type ID");
    TEST_ASSERT(!table.getRecordByHwTypeId(nullptr, idx) && !table.getRecordByHwTypeId("", idx), "no ID");

    // A probe-only record with a hardware type ID (as RSAO records are)
    DeviceTypeRecordDynamic rec = makeRecord("ExtHwType", "");
    rec.flags |= DeviceTypeRecord::FLAG_PROBE_ONLY;
    rec.setHwTypeId(freeHwTypeId);
    DeviceTypeIndexType addedIdx = 0;
    TEST_ASSERT(table.addRecord(rec, addedIdx) == DeviceTypeRecords::AddResult::Added, "added");
    TEST_ASSERT(table.getGeneration() > gen0, "generation increased");
    const DeviceTypeRecord* pRec = table.getRecordByHwTypeId(freeHwTypeId, idx);
    TEST_ASSERT(pRec && (idx == addedIdx) && (strcmp(pRec->deviceType, "ExtHwType") == 0), "found by hardware type ID");

    // The index was rebuilt; the one held before is unchanged
    std::shared_ptr<const CatalogueIndex> pSecond = table.getCatalogueIndex();
    TEST_ASSERT(pSecond != pFirst, "index rebuilt");
    TEST_ASSERT(!pFirst->findByHwTypeId(freeHwTypeId, idx), "earlier index unchanged");

    // Adding a record already present doesn't change the generation
    uint32_t gen1 = table.getGeneration();
    table.addRecord(rec, idx);
    TEST_ASSERT(table.getGeneration() == gen1, "already present: generation unchanged");
}

// Hardware type IDs are matched exactly: the same value in another scheme, another form of the value, or a prefix
// of an ID is a different ID
static void testHwTypeIdExactMatch()
{
    printf("Running testHwTypeIdExactMatch...\n");
    DeviceTypeRecords table;
    const char* ids[] = {"rsao:0x0084", "other:0x0084", "rsao:0x00841"};
    DeviceTypeIndexType addedIdx[3] = {};
    for (uint32_t i = 0; i < 3; i++)
    {
        DeviceTypeRecordDynamic rec = makeRecord(("Exact" + std::to_string(i)).c_str(), "");
        rec.flags |= DeviceTypeRecord::FLAG_PROBE_ONLY;
        rec.setHwTypeId(ids[i]);
        TEST_ASSERT(table.addRecord(rec, addedIdx[i]) == DeviceTypeRecords::AddResult::Added, "added");
    }
    for (uint32_t i = 0; i < 3; i++)
    {
        DeviceTypeIndexType idx = DEVICE_TYPE_INDEX_INVALID;
        TEST_ASSERT(table.getRecordByHwTypeId(ids[i], idx) && (idx == addedIdx[i]), ids[i]);
    }
    // Before and after the index is built
    table.getCatalogueIndex();
    DeviceTypeIndexType idx = DEVICE_TYPE_INDEX_INVALID;
    TEST_ASSERT(table.getRecordByHwTypeId("other:0x0084", idx) && (idx == addedIdx[1]), "other scheme, same value");
    TEST_ASSERT(!table.getRecordByHwTypeId("rsao:0x84", idx), "another form of the value isn't the same ID");
    TEST_ASSERT(!table.getRecordByHwTypeId("rsao:0x008", idx), "a prefix isn't the same ID");
    TEST_ASSERT(!table.getRecordByHwTypeId("RSAO:0x0084", idx), "case-sensitive");
    TEST_ASSERT(table.getRecord(addedIdx[0]) && (strcmp(table.getRecord(addedIdx[0])->hwTypeId, "rsao:0x0084") == 0),
                "the record keeps its ID");

    // The syntax check
    TEST_ASSERT(DeviceTypeRecord::isValidHwTypeId("rsao:0x008F") && DeviceTypeRecord::isValidHwTypeId("a:b") &&
                DeviceTypeRecord::isValidHwTypeId("usb-pid:1234:5678"), "valid IDs");
    TEST_ASSERT(!DeviceTypeRecord::isValidHwTypeId(nullptr) && !DeviceTypeRecord::isValidHwTypeId("") &&
                !DeviceTypeRecord::isValidHwTypeId("rsao:") && !DeviceTypeRecord::isValidHwTypeId(":1") &&
                !DeviceTypeRecord::isValidHwTypeId("RSAO:1") && !DeviceTypeRecord::isValidHwTypeId("rsao 1") &&
                !DeviceTypeRecord::isValidHwTypeId("rsao:0x 1") && !DeviceTypeRecord::isValidHwTypeId("0x0084") &&
                !DeviceTypeRecord::isValidHwTypeId("abcdefghijklmnopq:1"), "invalid IDs");
    std::string longest = "rsao:" + std::string(59, 'x');
    TEST_ASSERT(DeviceTypeRecord::isValidHwTypeId(longest.c_str()) && !DeviceTypeRecord::isValidHwTypeId((longest + "x").c_str()),
                "64 characters at most");
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// A type's scan priority set in place of its record's (DevMan "typeSettings")
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

static void testTypeScanPriority()
{
    printf("Running testTypeScanPriority...\n");
    DeviceTypeRecords table;
    // An extended record alone at a free address, with no scan priority of its own
    uint32_t addr = findFreeAddr(table, 0x50);
    DeviceTypeRecordDynamic rec = makeRecord("ScanTest", ("0x" + String(addr, 16)).c_str());
    rec.scanPriority = DeviceTypeRecord::SCAN_PRIORITY_NONE;
    DeviceTypeIndexType idx;
    TEST_ASSERT(table.addRecord(rec, idx) == DeviceTypeRecords::AddResult::Added, "record added");
    TEST_ASSERT(table.getScanPriority(idx) == DeviceTypeRecord::SCAN_PRIORITY_NONE, "the record's (none)");
    std::vector<std::vector<BusElemAddrType>> lists;
    table.getScanPriorityLists(lists);
    // (the last list holds every address not in a higher one)
    TEST_ASSERT(!inList(lists[0], addr) && !inList(lists[1], addr) && inList(lists[2], addr), "only in the last list");

    // Set high: in the first list, and the index rebuilt (a new generation)
    uint32_t generation = table.getGeneration();
    TEST_ASSERT(table.setScanPriority("ScanTest", 0), "set high");
    TEST_ASSERT(table.getGeneration() != generation, "generation changed");
    TEST_ASSERT(table.getScanPriority(idx) == 0, "high");
    table.getScanPriorityLists(lists);
    TEST_ASSERT(inList(lists[0], addr), "in the first list");

    // Low, then none
    TEST_ASSERT(table.setScanPriority("ScanTest", 2), "set low");
    table.getScanPriorityLists(lists);
    TEST_ASSERT(!inList(lists[0], addr) && inList(lists[2], addr), "in the last list");
    generation = table.getGeneration();
    TEST_ASSERT(table.setScanPriority("ScanTest", 2) && (table.getGeneration() == generation), "unchanged: no new generation");
    TEST_ASSERT(table.setScanPriority("ScanTest", DeviceTypeRecord::SCAN_PRIORITY_NONE), "set none");
    table.getScanPriorityLists(lists);
    TEST_ASSERT(!inList(lists[0], addr) && inList(lists[2], addr), "only in the last list again");

    // Errors
    TEST_ASSERT(!table.setScanPriority("NoSuchType", 0), "unknown key");
    TEST_ASSERT(!table.setScanPriority("ScanTest", 5), "invalid priority");

    // A base record's priority can be changed too
    std::vector<DeviceTypeIndexType> cands;
    uint32_t baseAddr = 0;
    for (uint32_t a = 0; (a <= CatalogueIndex::MAX_ADDR) && (baseAddr == 0); a++)
    {
        cands = table.getIdentCandidates(a);
        if ((cands.size() == 1) && (cands[0] < DeviceTypeRecords::getNumBaseRecords()) && inList(lists[0], a))
            baseAddr = a;
    }
    TEST_ASSERT(baseAddr != 0, "a base record alone at an address in the first list");
    const DeviceTypeRecord* pBase = table.getRecord(cands[0]);
    TEST_ASSERT(pBase && table.setScanPriority(pBase->deviceType, DeviceTypeRecord::SCAN_PRIORITY_NONE), "base record set none");
    table.getScanPriorityLists(lists);
    TEST_ASSERT(!inList(lists[0], baseAddr), "base record's address out of the first list");
    TEST_ASSERT(pBase->scanPriority == 0, "the record itself is unchanged");
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// A type limited to some slots (DevMan "typeSettings" identSlots)
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

static bool contains(const std::vector<DeviceTypeIndexType>& idxs, DeviceTypeIndexType idx)
{
    return std::find(idxs.begin(), idxs.end(), idx) != idxs.end();
}

static void testIdentSlots()
{
    printf("Running testIdentSlots...\n");
    DeviceTypeRecords table;
    uint32_t addr = findFreeAddr(table, 0x50);
    char addrs[8];
    snprintf(addrs, sizeof(addrs), "0x%02x", addr);
    DeviceTypeIndexType idx = 0;
    TEST_ASSERT(table.addRecord(makeRecord("SlotTest", addrs), idx) == DeviceTypeRecords::AddResult::Added, "added");

    // No limit: a candidate and reserved on every slot
    TEST_ASSERT(table.getIdentSlots(idx) == 0, "no limit to start with");
    for (uint32_t slot : {0u, 1u, 7u, 63u})
        TEST_ASSERT(contains(table.getIdentCandidates(addr, slot), idx) && table.isAddrReserved(addr, slot),
                    "candidate and reserved on every slot");

    // Limited to slot 7: only there; the address-only lookups still see it
    uint32_t generation = table.getGeneration();
    TEST_ASSERT(table.setIdentSlots("SlotTest", 1ull << 7), "limit to slot 7");
    TEST_ASSERT(table.getGeneration() != generation, "generation changed");
    TEST_ASSERT(table.getIdentSlots(idx) == (1ull << 7), "slot mask");
    TEST_ASSERT(contains(table.getIdentCandidates(addr, 7), idx) && table.isAddrReserved(addr, 7), "slot 7");
    TEST_ASSERT(table.getIdentCandidates(addr, 5).empty() && !table.isAddrReserved(addr, 5), "not slot 5");
    TEST_ASSERT(table.getIdentCandidates(addr, 0).empty() && !table.isAddrReserved(addr, 0), "not the main bus");
    TEST_ASSERT(contains(table.getIdentCandidates(addr), idx) && table.isAddrReserved(addr), "address-only unchanged");
    TEST_ASSERT(table.getDeviceTypeIdxsForAddr(addr, 5).empty() && contains(table.getDeviceTypeIdxsForAddr(addr, 7), idx),
                "known types by slot");
    generation = table.getGeneration();
    TEST_ASSERT(table.setIdentSlots("SlotTest", 1ull << 7) && (table.getGeneration() == generation), "unchanged: no new generation");

    // Main bus and slot 63
    TEST_ASSERT(table.setIdentSlots("SlotTest", 1ull | (1ull << 63)), "main bus and slot 63");
    TEST_ASSERT(contains(table.getIdentCandidates(addr, 0), idx) && contains(table.getIdentCandidates(addr, 63), idx) &&
                table.getIdentCandidates(addr, 7).empty(), "main bus and slot 63 only");
    TEST_ASSERT(table.getIdentCandidates(addr, 64).empty(), "no slot beyond 63");

    // Another type at the same address without a limit is a candidate on every slot, and keeps the address reserved
    DeviceTypeIndexType otherIdx = 0;
    TEST_ASSERT(table.addRecord(makeRecord("SlotOther", addrs), otherIdx) == DeviceTypeRecords::AddResult::Added, "other added");
    std::vector<DeviceTypeIndexType> cands = table.getIdentCandidates(addr, 7);
    TEST_ASSERT((cands.size() == 1) && (cands[0] == otherIdx) && table.isAddrReserved(addr, 7), "other on slot 7");
    cands = table.getIdentCandidates(addr, 0);
    TEST_ASSERT((cands.size() == 2) && contains(cands, idx) && contains(cands, otherIdx), "both on the main bus");
    TEST_ASSERT(table.setPolicy("SlotOther", DeviceTypeRecord::POLICY_DISABLED) == DeviceTypeRecords::PolicyResult::Set, "other disabled");

    // A limited type that claims its address (DISABLED_CLAIM) blocks the hook only on its slots
    TEST_ASSERT(table.setPolicy("SlotTest", DeviceTypeRecord::POLICY_DISABLED_CLAIM) == DeviceTypeRecords::PolicyResult::Set, "claim");
    TEST_ASSERT(table.isAddrHookBlocked(addr, 0) && table.isAddrReserved(addr, 0), "claimed on the main bus");
    TEST_ASSERT(!table.isAddrHookBlocked(addr, 7) && !table.isAddrReserved(addr, 7), "not claimed on slot 7");
    TEST_ASSERT(table.isAddrHookBlocked(addr), "address-only: claimed");
    TEST_ASSERT(table.getDeviceTypeIdxsForAddr(addr, 0).size() == 1 && table.getDeviceTypeIdxsForAddr(addr, 7).empty(),
                "claim-only known types by slot");
    TEST_ASSERT(table.setPolicy("SlotTest", DeviceTypeRecord::POLICY_ENABLED) == DeviceTypeRecords::PolicyResult::Set, "enabled");

    // Limit removed (0): every slot again
    TEST_ASSERT(table.setIdentSlots("SlotTest", 0), "limit removed");
    TEST_ASSERT(contains(table.getIdentCandidates(addr, 7), idx) && contains(table.getIdentCandidates(addr, 5), idx), "every slot");

    // Errors
    TEST_ASSERT(!table.setIdentSlots("NoSuchType", 1), "unknown key");

    // Other addresses are unaffected (no limited record there)
    DeviceTypeIndexType baseFirst = 0;
    uint32_t baseAddr = findUsedAddr(table, baseFirst);
    TEST_ASSERT(table.getIdentCandidates(baseAddr, 5) == table.getIdentCandidates(baseAddr), "other addresses unchanged");
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// A bulk update (a device type file loading) increases the generation once; lookups see each record as it is added
/////////////////////////////////////////////////////////////////////////////////////////////////////////////////

static void testBulkUpdate()
{
    printf("Running testBulkUpdate...\n");
    DeviceTypeRecords table;
    uint32_t gen0 = table.getGeneration();
    const char* hwTypeId = "test:bulk";
    DeviceTypeIndexType idx = 0;
    {
        DeviceTypeRecords::BulkUpdate bulk(table);
        DeviceTypeRecordDynamic a = makeRecord("BulkA", "");
        a.flags |= DeviceTypeRecord::FLAG_PROBE_ONLY;
        a.setHwTypeId(hwTypeId);
        TEST_ASSERT(table.addRecord(a, idx) == DeviceTypeRecords::AddResult::Added, "bulk: first added");
        TEST_ASSERT(table.getGeneration() == gen0, "bulk: generation unchanged while it lasts");
        DeviceTypeIndexType foundIdx = DEVICE_TYPE_INDEX_INVALID;
        TEST_ASSERT(table.getRecordByHwTypeId(hwTypeId, foundIdx) && (foundIdx == idx), "bulk: lookups see the record added");
        {
            DeviceTypeRecords::BulkUpdate nested(table);
            TEST_ASSERT(table.addRecord(makeRecord("BulkB", ""), idx) == DeviceTypeRecords::AddResult::Added, "bulk: nested add");
        }
        TEST_ASSERT(table.getGeneration() == gen0, "bulk: nested end doesn't end it");
    }
    TEST_ASSERT(table.getGeneration() == gen0 + 1, "bulk: generation increased once");

    // A bulk update with no change doesn't increase it; a single change outside one does
    {
        DeviceTypeRecords::BulkUpdate bulk(table);
    }
    TEST_ASSERT(table.getGeneration() == gen0 + 1, "empty bulk: generation unchanged");
    TEST_ASSERT(table.addRecord(makeRecord("Single", ""), idx) == DeviceTypeRecords::AddResult::Added, "single added");
    TEST_ASSERT(table.getGeneration() == gen0 + 2, "single change: generation increased");
}

int main(int argc, char** argv)
{
    if (argc > 1)
        testMatchesGeneratorTables(argv[1]);
    else
        testFail("testMatchesGeneratorTables", "no expected index file given");
    testExtendedScanPriority();
    testCandidateOrder();
    testHwTypeIdAndGeneration();
    testHwTypeIdExactMatch();
    testTypeScanPriority();
    testIdentSlots();
    testBulkUpdate();
    return testSummary("test_catalogue_index");
}
