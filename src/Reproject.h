#pragma once

// A tilted orthographic picture of the map shown again for a view a moment later: turned, zoomed and moved as the ground
// at the character's feet turned, zoomed and moved. Exact for that plane; what stands over it is off by how much its lean
// changed meanwhile (told by a_lean, so a picture too old is not used).
namespace Reproject
{
    // a_old, a_new: world -> clip space of the picture there is and of the view wanted (their first two rows are used).
    // a_uv: where on the picture (u, v) of the view is: u' = uv[0] + uv[1] u + uv[2] v, v' = uv[3] + uv[4] u + uv[5] v.
    // a_lean: how far off, in halves of the picture, a point one unit over the plane is
    inline bool Map(const float (&a_old)[4][4], const float (&a_new)[4][4], float a_z, float (&a_uv)[6], float (&a_lean)[2])
    {
        const double a = a_new[0][0], b = a_new[0][1], c = a_new[1][0], d = a_new[1][1];
        const double det = a * d - b * c;
        if (std::abs(det) < 1.0e-6 * (a * a + b * b + c * c + d * d) || det == 0.0) {
            return false;  // seen edge on
        }
        const double inverse[2][2]{ { d / det, -b / det }, { -c / det, a / det } };
        double       turn[2][2]{}, move[2]{};
        for (int i = 0; i < 2; ++i) {
            for (int j = 0; j < 2; ++j) {
                turn[i][j] = a_old[i][0] * inverse[0][j] + a_old[i][1] * inverse[1][j];
            }
            move[i] = static_cast<double>(a_old[i][2]) * a_z + a_old[i][3];
            for (int j = 0; j < 2; ++j) {
                move[i] -= turn[i][j] * (static_cast<double>(a_new[j][2]) * a_z + a_new[j][3]);
            }
            a_lean[i] = static_cast<float>(turn[i][0] * a_new[0][2] + turn[i][1] * a_new[1][2] - a_old[i][2]);
        }
        a_uv[0] = static_cast<float>(0.5 * (1.0 - turn[0][0] + turn[0][1] + move[0]));
        a_uv[1] = static_cast<float>(turn[0][0]);
        a_uv[2] = static_cast<float>(-turn[0][1]);
        a_uv[3] = static_cast<float>(0.5 * (1.0 + turn[1][0] - turn[1][1] - move[1]));
        a_uv[4] = static_cast<float>(-turn[1][0]);
        a_uv[5] = static_cast<float>(turn[1][1]);
        return true;
    }

    // all of the view (a_round: of the circle in it) on the picture, but for a_slack of its size
    inline bool Covers(const float (&a_uv)[6], bool a_round, float a_slack)
    {
        const int n = a_round ? 16 : 4;
        for (int i = 0; i < n; ++i) {
            const float t = 6.2831853f * static_cast<float>(i) / 16.0f;
            const float u = a_round ? 0.5f + 0.5f * std::cos(t) : static_cast<float>(i & 1);
            const float v = a_round ? 0.5f + 0.5f * std::sin(t) : static_cast<float>(i >> 1);
            const float x = a_uv[0] + a_uv[1] * u + a_uv[2] * v, y = a_uv[3] + a_uv[4] * u + a_uv[5] * v;
            if (!(x >= -a_slack && x <= 1.0f + a_slack && y >= -a_slack && y <= 1.0f + a_slack)) {
                return false;
            }
        }
        return true;
    }
}
