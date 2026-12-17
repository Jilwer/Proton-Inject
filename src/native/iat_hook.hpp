#pragma once

#include "native/pe_export.hpp"
#include "native/proc_mem.hpp"

#include <optional>
#include <string>
#include <vector>

namespace proton_inject {

struct IatHook {
    IatSlot iat;
    std::string owner;
    std::string function;
};

[[nodiscard]] std::optional<IatHook> find_process_iat(const ProcMem& mem,
                                                      const std::vector<Mapping>& maps);

}  // namespace proton_inject
