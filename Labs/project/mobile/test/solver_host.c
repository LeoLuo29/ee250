/*
 * Runs the mobile's C solver on a PC, for tests/test_ips_ref.py, which
 * compares it with the NumPy reference (tools/ips_ref.py) on the same input.
 *
 * Build:  cc -O2 -std=c99 -I../main solver_host.c ../main/ips_solver.c -lm
 *
 * Reads one case per line from stdin:
 *   <method 3d|fz> <n> <sigma_r> <z> <room_x> <room_y> <room_z> <max_iter>
 *   <cond_max> then n times <ax> <ay> <az> <d>
 * and prints one line per case:
 *   <x> <y> <z> <sx> <sy> <sz> <residual> <flags or ->
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */
#include <stdio.h>
#include <string.h>

#include "ips_solver.h"

int main(void)
{
    char method[8];
    int n;
    double sigma, z;
    ips_solver_cfg_t cfg;
    while (scanf("%7s %d %lf %lf %lf %lf %lf %d %lf", method, &n, &sigma, &z,
                 &cfg.room[0], &cfg.room[1], &cfg.room[2], &cfg.max_iter,
                 &cfg.cond_max) == 9) {
        double a[IPS_MAX_ANCHORS][3], d[IPS_MAX_ANCHORS];
        if (n < 0 || n > IPS_MAX_ANCHORS) return 2;
        for (int i = 0; i < n; i++) {
            if (scanf("%lf %lf %lf %lf", &a[i][0], &a[i][1], &a[i][2], &d[i]) != 4) return 2;
        }
        ips_fix_t f;
        if (strcmp(method, "3d") == 0) {
            ips_solve_3d(&cfg, n, (const double (*)[3])a, d, sigma, z, &f);
        } else {
            ips_solve_fixedz(&cfg, n, (const double (*)[3])a, d, sigma, z, &f);
        }
        char flags[64];
        ips_flags_str(f.flags, flags, sizeof(flags));
        printf("%.12g %.12g %.12g %.12g %.12g %.12g %.12g %s\n", f.p[0], f.p[1], f.p[2],
               f.s[0], f.s[1], f.s[2], f.residual_m, flags[0] ? flags : "-");
    }
    return 0;
}
