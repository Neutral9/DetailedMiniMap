#pragma once

#include <d3d11.h>

// The detailed log: how long the GPU itself takes over what we draw - its clock read before and after the draws, the
// answers taken frames later (never waited for: that would stall the game).
struct GpuTimer
{
    struct Slot
    {
        ID3D11Query* clock = nullptr;  // its rate, and whether it held steady
        ID3D11Query* from = nullptr;
        ID3D11Query* to = nullptr;
        bool         pending = false, local = false;
    };
    Slot  slots[8];
    Slot* open = nullptr;
    bool  failed = false;

    void Begin(ID3D11Device* a_device, ID3D11DeviceContext* a_context, bool a_local)
    {
        open = nullptr;
        const auto free = failed ? std::end(slots) : std::ranges::find_if(slots, [](const Slot& a_s) { return !a_s.pending; });
        if (free == std::end(slots)) {
            return;  // all waiting for their answers: this picture goes unmeasured
        }
        if (!free->to) {
            const D3D11_QUERY_DESC clock{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }, stamp{ D3D11_QUERY_TIMESTAMP, 0 };
            if (FAILED(a_device->CreateQuery(&clock, &free->clock)) || FAILED(a_device->CreateQuery(&stamp, &free->from)) || FAILED(a_device->CreateQuery(&stamp, &free->to))) {
                failed = true;
                logger::warn("no GPU timer queries - the GPU's time is not measured");
                return;
            }
        }
        open = free;
        open->local = a_local;
        a_context->Begin(open->clock);
        a_context->End(open->from);
    }

    void End(ID3D11DeviceContext* a_context)
    {
        if (open) {
            a_context->End(open->to);
            a_context->End(open->clock);
            open->pending = true;
            open = nullptr;
        }
    }

    // a_note(microseconds, local) for each answer come in
    template <class F>
    void Collect(ID3D11DeviceContext* a_context, F&& a_note)
    {
        for (auto& q : slots) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
            UINT64                              from = 0, to = 0;
            if (!q.pending || a_context->GetData(q.clock, &clock, sizeof(clock), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                a_context->GetData(q.from, &from, sizeof(from), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                a_context->GetData(q.to, &to, sizeof(to), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                continue;
            }
            q.pending = false;
            if (clock.Disjoint || clock.Frequency == 0 || to < from) {
                continue;  // its clock changed meanwhile: worth nothing
            }
            const auto us = static_cast<std::int64_t>(static_cast<double>(to - from) * 1.0e6 / static_cast<double>(clock.Frequency));
            a_note(us, q.local);
        }
    }
};
