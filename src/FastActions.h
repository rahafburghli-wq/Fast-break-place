#pragma once

#include <pl/Mod.hpp>

namespace fast_break_place {

class FastActionsMod {
public:
    static FastActionsMod& instance();

    bool load(pl::mod::ModContext& context);
    bool enable(pl::mod::ModContext& context);
    bool disable(pl::mod::ModContext& context);
    bool unload(pl::mod::ModContext& context);

    void toggleFastBreak(bool enabled);
    void toggleFastPlace(bool enabled);

private:
    FastActionsMod() = default;
};

} // namespace fast_break_place
