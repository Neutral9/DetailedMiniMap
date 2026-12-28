#pragma once

#include <d3d11.h>

#include <map>
#include <vector>

// The models' geometry in a few big buffers instead of two small ones each: drawing goes from model to model without
// changing buffers. Not locked: its user does.
class Arena
{
public:
    static constexpr UINT kVertex = sizeof(float) * 3, kIndex = sizeof(std::uint32_t);
    static constexpr UINT kPageVertices = (4u << 20) / kVertex, kPageIndices = (4u << 20) / kIndex;

    struct Place
    {
        int  page = -1;  // -1: nowhere
        UINT vertex = 0, vertices = 0, index = 0, indices = 0;

        explicit operator bool() const { return page >= 0; }
    };

    struct Page
    {
        ID3D11Buffer* vb = nullptr;
        ID3D11Buffer* ib = nullptr;

    private:
        friend class Arena;
        // the free ranges of a buffer: from where, how many
        struct Free
        {
            std::map<UINT, UINT> ranges;
            UINT                 size = 0;

            void Reset(UINT a_size)
            {
                size = a_size;
                ranges = { { 0u, a_size } };
            }
            bool Take(UINT a_n, UINT& a_at)
            {
                for (auto it = ranges.begin(); it != ranges.end(); ++it) {
                    if (it->second < a_n) {
                        continue;
                    }
                    a_at = it->first;
                    const UINT rest = it->second - a_n;
                    ranges.erase(it);
                    if (rest) {
                        ranges.emplace(a_at + a_n, rest);
                    }
                    return true;
                }
                return false;
            }
            void Give(UINT a_at, UINT a_n)
            {
                if (a_n == 0) {
                    return;
                }
                auto next = ranges.lower_bound(a_at);
                if (next != ranges.end() && a_at + a_n == next->first) {
                    a_n += next->second;
                    next = ranges.erase(next);
                }
                if (next != ranges.begin()) {
                    if (const auto before = std::prev(next); before->first + before->second == a_at) {
                        before->second += a_n;
                        return;
                    }
                }
                ranges.emplace(a_at, a_n);
            }
            bool Whole() const { return ranges.size() == 1 && ranges.begin()->second == size; }
        };
        Free vertices, indices;
    };

    // render thread; nowhere: no memory for it
    Place Add(ID3D11Device* a_device, ID3D11DeviceContext* a_context, const std::vector<float>& a_vertices, const std::vector<std::uint32_t>& a_indices)
    {
        Place p;
        p.vertices = static_cast<UINT>(a_vertices.size() / 3);
        p.indices = static_cast<UINT>(a_indices.size());
        if (p.vertices == 0 || p.indices == 0) {
            return {};
        }
        for (std::size_t i = 0; i < pages.size() && !p; ++i) {
            if (pages[i].vb && Fit(pages[i], p)) {
                p.page = static_cast<int>(i);
            }
        }
        if (!p) {
            const int at = NewPage(a_device, std::max(kPageVertices, p.vertices), std::max(kPageIndices, p.indices));
            if (at < 0 || !Fit(pages[at], p)) {
                return {};
            }
            p.page = at;
        }
        const auto&     page = pages[p.page];
        const D3D11_BOX v{ p.vertex * kVertex, 0, 0, (p.vertex + p.vertices) * kVertex, 1, 1 }, n{ p.index * kIndex, 0, 0, (p.index + p.indices) * kIndex, 1, 1 };
        a_context->UpdateSubresource(page.vb, 0, &v, a_vertices.data(), 0, 0);
        a_context->UpdateSubresource(page.ib, 0, &n, a_indices.data(), 0, 0);
        return p;
    }

    // any thread: only the books (what the GPU still draws from there is drawn before anything new is written)
    void Remove(Place& a_place)
    {
        if (a_place) {
            pages[a_place.page].vertices.Give(a_place.vertex, a_place.vertices);
            pages[a_place.page].indices.Give(a_place.index, a_place.indices);
        }
        a_place = {};
    }

    // render thread: the empty pages go, but for one
    void Trim()
    {
        bool kept = false;
        for (auto& p : pages) {
            if (p.vb && p.vertices.Whole() && p.indices.Whole() && std::exchange(kept, true)) {
                p.vb->Release();
                p.ib->Release();
                p = {};
            }
        }
    }

    const std::vector<Page>& Pages() const { return pages; }

    std::size_t Bytes() const
    {
        std::size_t sum = 0;
        for (const auto& p : pages) {
            sum += p.vb ? static_cast<std::size_t>(p.vertices.size) * kVertex + static_cast<std::size_t>(p.indices.size) * kIndex : 0;
        }
        return sum;
    }

private:
    static bool Fit(Page& a_page, Place& a_place)
    {
        if (!a_page.vertices.Take(a_place.vertices, a_place.vertex)) {
            return false;
        }
        if (!a_page.indices.Take(a_place.indices, a_place.index)) {
            a_page.vertices.Give(a_place.vertex, a_place.vertices);
            return false;
        }
        return true;
    }

    int NewPage(ID3D11Device* a_device, UINT a_vertices, UINT a_indices)
    {
        Page                    page;
        const D3D11_BUFFER_DESC vd{ a_vertices * kVertex, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
        const D3D11_BUFFER_DESC id{ a_indices * kIndex, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0 };
        if (FAILED(a_device->CreateBuffer(&vd, nullptr, &page.vb))) {
            return -1;
        }
        if (FAILED(a_device->CreateBuffer(&id, nullptr, &page.ib))) {
            page.vb->Release();
            return -1;
        }
        page.vertices.Reset(a_vertices);
        page.indices.Reset(a_indices);
        for (std::size_t i = 0; i < pages.size(); ++i) {
            if (!pages[i].vb) {
                pages[i] = std::move(page);
                return static_cast<int>(i);
            }
        }
        pages.push_back(std::move(page));
        return static_cast<int>(pages.size() - 1);
    }

    std::vector<Page> pages;  // a page's number stays its own: a freed one leaves a hole, filled by the next new one
};
