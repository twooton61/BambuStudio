#ifndef slic3r_PresetImport_hpp_
#define slic3r_PresetImport_hpp_

#include "Preset.hpp"

namespace Slic3r {

struct PreparedPresetConfig {
    DynamicPrintConfig config;
    std::string missing_parent;
};

// Resolve a standalone preset file against the bundle's saved parent.
PreparedPresetConfig prepare_preset_config(PresetCollection &collection, DynamicPrintConfig config);

} // namespace Slic3r

#endif
