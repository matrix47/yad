// The snapshot's key table: lookups, a fixed table ignoring other keys, subsets merging back into
// their parent, and switching tables keeping the shared keys' values.

#include "yad/types.hpp"

#include <cstdio>
#include <string>

using namespace yad;

static int g_failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++g_failures;
    }
}

int main() {
    // KeyTable: ids are indexes, find never adds, many keys survive rehashing.
    auto table = std::make_shared<KeyTable>();
    check(table->add("cpu.total") == 0 && table->add("nas.cpu.total") == 1, "ids in order");
    check(table->add("cpu.total") == 0 && table->size() == 2, "add is idempotent");
    check(table->find("mem.used_pct") == -1 && table->size() == 2, "find does not add");
    for (int i = 0; i < 500; ++i) table->add("nas.disk.d" + std::to_string(i) + ".used_pct");
    bool allFound = true;
    for (int i = 0; i < 500; ++i) {
        const std::string k = "nas.disk.d" + std::to_string(i) + ".used_pct";
        allFound = allFound && table->find(k) == static_cast<KeyId>(i + 2) && table->key(i + 2) == k;
    }
    check(allFound, "500 keys after rehashing");
    table->add("ha.sensor.temp");
    table->add("ha.sensor.temp.unit_of_measurement");

    // A fixed table: other keys are ignored.
    Snapshot snap(table);
    snap.set("cpu.total", 42.0);
    snap.set("load.1m", 1.5);  // not in the table
    check(snap.getDouble("cpu.total") == 42.0, "known key kept");
    check(!snap.contains("load.1m"), "unknown key ignored");
    check(snap.getDouble(table->find("cpu.total")) == 42.0, "read by id");
    check(!snap.setIfChanged("cpu.total", SnapshotValue::fromDouble(42.0)), "same value is no change");
    check(snap.setIfChanged("cpu.total", SnapshotValue{}), "an empty value is a change");
    check(snap.contains("cpu.total") && snap.find("cpu.total")->type == SnapshotValue::Type::None,
          "an empty value is present");

    // A subset merges into its parent by id; erasing its keys and a prefix.
    Snapshot nas(keySubset(table, "nas."));
    check(nas.keyTable()->size() == 501, "subset holds the prefix's keys");
    nas.set("nas.cpu.total", 7.0);
    nas.set("nas.disk.d3.used_pct", 30.0);
    nas.set("cpu.total", 1.0);  // outside the subset
    snap.mergeFrom(nas);
    check(snap.getDouble("nas.cpu.total") == 7.0 && snap.getDouble("nas.disk.d3.used_pct") == 30.0, "merged");
    check(snap.find("cpu.total")->type == SnapshotValue::Type::None, "merge leaves other keys");
    snap.eraseKeysOf(nas);
    check(!snap.contains("nas.cpu.total") && !snap.contains("nas.disk.d3.used_pct"), "keys of erased");
    snap.mergeFrom(nas);
    snap.erasePrefix("nas.disk.");
    check(snap.contains("nas.cpu.total") && !snap.contains("nas.disk.d3.used_pct"), "prefix erased");

    // An open snapshot grows its own table, merges by name, and keeps values when given a table.
    Snapshot open;
    open.set("ha.sensor.temp", 21.5);
    open.set("ha.sensor.temp.friendly_name", 1.0);
    snap.mergeFrom(open);
    check(snap.getDouble("ha.sensor.temp") == 21.5, "merge by name");
    open.useKeys(keySubset(table, "ha."));
    check(open.getDouble("ha.sensor.temp") == 21.5, "value kept across tables");
    check(!open.contains("ha.sensor.temp.friendly_name"), "key outside the new table dropped");
    open.clear();
    check(!open.contains("ha.sensor.temp"), "cleared");

    int count = 0;
    snap.forEach([&](std::string_view, const SnapshotValue &) { ++count; });
    check(count == 3, "forEach visits the keys held");

    if (g_failures == 0) std::printf("snapshot: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
