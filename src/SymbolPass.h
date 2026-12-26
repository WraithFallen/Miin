#pragma once

namespace miin {

// Adds function names to the report the previous launch left, where a mod ships its .pdb file. Done now and not during the
// crash, because reading a .pdb needs memory and locks a crashing game may not have. kDataLoaded; works on its own thread
// and only when there is such a report.
void nameKeptReport() noexcept;

} // namespace miin
