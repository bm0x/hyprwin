#include "Layout.hpp"

#include "DwindleLayout.hpp"
#include "MasterLayout.hpp"
#include "MonocleLayout.hpp"

namespace hw::layout {

std::unique_ptr<ILayout> makeLayout(const std::string& name) {
    if (name == "master")
        return std::make_unique<MasterLayout>();
    if (name == "monocle")
        return std::make_unique<MonocleLayout>();
    return std::make_unique<DwindleLayout>();
}

}
