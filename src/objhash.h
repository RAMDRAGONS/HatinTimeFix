#pragma once

// UE3 finds objects by name through two hash tables of 32768 buckets each (by name, and by
// name and outer). With the 700k+ objects a large mod set loads, every lookup walks chains
// of about 22 objects scattered across memory; CreateExport does one per export. This moves
// both tables to 2^20 buckets.
namespace objhash
{
	// Must run before the engine hashes its first object.
	void enlarge();
}
