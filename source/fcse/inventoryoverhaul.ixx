module;

#include <common.hxx>
#include <fcse_api.h>

export module inventoryoverhaul;

// Inventory Overhaul draws its notebook pages on hud.mgb's page and copies that page onto the
// notebook, laid out for the stock canvas. Read the way it reaches the element
// (mods/inventory-overhaul/src/engine/magma.cpp), through Magma's GenericObjectServer.
namespace
{
    using FindGeneric_t = void* (__thiscall*)(void* pServer, const uint32_t* pId);
    using GenericTarget_t = void* (__thiscall*)(void* pGeneric);

    // CMagmaFacade::GetGenericObject<Keyframe>, whose `mov ecx, [server]` sits at +4.
    FCSE::Relocation<const uint8_t*> GetKeyframe{ FCSE::Uplay(0x00534500) };
    FCSE::Relocation<FindGeneric_t> FindGeneric{ FCSE::Uplay(0x00AA6F60) };
    FCSE::Relocation<GenericTarget_t> GenericTarget{ FCSE::Uplay(0x00AA65C0) };

    constexpr uint32_t nNotebookId = 0x51B49D02; // CRC-32 of "IO_NOTEBOOK"
    constexpr ptrdiff_t nGenericTarget = 0x0C;
    constexpr ptrdiff_t nElementFlags = 0x34;    // bit 0 is visibility, as magma's SetVisible writes it
}

// False without Inventory Overhaul, or while its notebook is put away.
export bool InventoryOverhaulNotebookShown()
{
    static void* const* pServer = []() -> void* const*
    {
        const uint8_t* p = GetKeyframe.get();
        if (p == nullptr || !FindGeneric || !GenericTarget || *reinterpret_cast<const uint16_t*>(p + 4) != 0x0D8B)
            return nullptr;
        return *reinterpret_cast<void* const* const*>(p + 6);
    }();

    if (pServer == nullptr || *pServer == nullptr)
        return false;

    auto* pGeneric = static_cast<uint8_t*>(FindGeneric(*pServer, &nNotebookId));
    if (pGeneric == nullptr)
        return false;

    auto* pElement = static_cast<const uint8_t*>(GenericTarget(pGeneric + nGenericTarget));
    return pElement != nullptr && (pElement[nElementFlags] & 1) != 0;
}
