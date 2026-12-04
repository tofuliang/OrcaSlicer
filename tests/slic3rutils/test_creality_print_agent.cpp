#include <catch2/catch_all.hpp>
#include <string>
#include <vector>

#include "catch2/catch_test_macros.hpp"
#include "catch2/matchers/catch_matchers.hpp"
#include "catch2/matchers/catch_matchers_floating_point.hpp"
#include "slic3r/Utils/CrealityPrintAgent.hpp"

using namespace Slic3r;

TEST_CASE("CFS parsing keeps box environment independently of loaded slots", "[CrealityPrintAgent][Regression]")
{
    const std::string response = R"({
        "boxsInfo": {
            "materialBoxs": [
                {
                    "id": 0,
                    "state": 1,
                    "type": 1,
                    "temp": 99.0,
                    "humidity": 99.0,
                    "materials": []
                },
                {
                    "id": 4,
                    "state": 1,
                    "type": 0,
                    "temp": 28.5,
                    "humidity": 47.4,
                    "materials": [
                        {"id": 0, "state": 0, "vendor": "", "type": ""},
                        {"id": 1, "state": 0, "vendor": "", "type": ""},
                        {"id": 2, "state": 0, "vendor": "", "type": ""},
                        {"id": 3, "state": 0, "vendor": "", "type": ""}
                    ]
                },
                {
                    "id": 9,
                    "state": 1,
                    "type": 0,
                    "materials": [
                        {"id": 2, "state": 2, "vendor": "Creality", "type": "PLA", "name": "Hyper PLA", "color": "#0ABCDEF"}
                    ]
                }
            ]
        }
    })";

    std::vector<CrealityPrintAgent::CFSSlot> slots;
    std::vector<CrealityPrintAgent::CFSBox>  boxes;
    std::string                              error;

    REQUIRE(CrealityPrintAgent::parse_cfs_response(response, slots, boxes, error));
    CHECK(error.empty());
    REQUIRE(boxes.size() == 2);
    CHECK(boxes[0].box_id == 0);
    CHECK(boxes[0].humidity_percent == 47);
    CHECK_THAT(boxes[0].box_temperature, Catch::Matchers::WithinAbs(28.5f, 0.001f));
    CHECK(boxes[1].box_id == 1);
    CHECK(boxes[1].humidity_percent == -1);
    CHECK_THAT(boxes[1].box_temperature, Catch::Matchers::WithinAbs(-1.0f, 0.001f));

    REQUIRE(slots.size() == 1);
    CHECK(slots[0].box_id == 1);
    CHECK(slots[0].slot_id == 2);
    CHECK(slots[0].color_hex == "#ABCDEF");
}

TEST_CASE("CFS local preset identity wins over matching K2 material", "[CrealityPrintAgent][Regression]")
{
    CrealityPrintAgent::CFSSlot slot;
    slot.vendor        = "Generic";
    slot.brand_name    = "Generic ASA @K2 Pro-all";
    slot.filament_type = "ASA";

    CrealityPrintAgent::CFSSlotMaterialCacheEntry cached;
    cached.vendor      = slot.vendor;
    cached.name        = slot.brand_name;
    cached.type        = slot.filament_type;
    cached.material_id = "RScrAM7qssIS1RQC";

    K2Material material;
    material.id     = "00007";
    material.vendor = slot.vendor;
    material.name   = slot.brand_name;
    material.type   = slot.filament_type;

    const std::string resolved = CrealityPrintAgent::resolve_cfs_tray_info_idx(&cached, {material}, slot);
    CHECK(resolved == cached.material_id);
}
