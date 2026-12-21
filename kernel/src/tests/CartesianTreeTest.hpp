#pragma once

#include "core/sched/CartesianTree.hpp"

namespace oz {

inline int test_cartesian_tree_algorithms() {
    SchedNode a, b, c, d, e, f;
    a.is_infinite = true;
    a.remaining_us = ~0ULL;

    b.remaining_us = 10;
    c.remaining_us = 40;
    d.remaining_us = 25;
    e.remaining_us = 15;
    f.remaining_us = 30;

    SchedNode* root = nullptr;
    cartesianPush(root, nullptr, &a);
    if (root != &a) return 1;

    cartesianPush(root, &a, &b);
    if (root != &b || b.cartesian_left != &a) return 2;

    cartesianPush(root, &b, &c);
    if (root != &b || b.cartesian_right != &c) return 3;

    cartesianPush(root, &c, &d);
    cartesianPush(root, &d, &e);
    cartesianPush(root, &e, &f);

    if (root != &b) return 4;
    if (b.cartesian_left != &a) return 5;
    if (b.cartesian_right != &e) return 6;
    if (e.cartesian_left != &d) return 7;
    if (d.cartesian_left != &c) return 8;
    if (e.cartesian_right != &f) return 9;
    if (f.cartesian_right != nullptr) return 10;

    cartesianPopLeaf(root, &f);
    if (e.cartesian_right != nullptr) return 11;

    SchedNode* sub_root = cartesianSplitAt(root, &b, 5);
    if (root != &a) return 12;
    if (sub_root != &e) return 13;
    if (sub_root->lazy_delta != 5) return 14;
    if (sub_root->get_effective_remaining() != 10) return 15;

    cartesianPushDown(sub_root);
    if (sub_root->remaining_us != 10 || sub_root->lazy_delta != 0) return 16;
    if (d.lazy_delta != 5) return 17;
    if (d.get_effective_remaining() != 20) return 18;

    SchedNode* merged = cartesianZipMerge(root, sub_root);
    if (merged != &e) return 19;
    if (e.cartesian_left != &d) return 20;
    if (d.cartesian_left != &c) return 21;
    if (c.cartesian_left != &a) return 22;
    if (a.cartesian_parent != &c) return 23;

    // Generalized non-root cartesianSplitAt tests (with pending lazy_delta)
    {
        SchedNode sa, sb, sc, sd, se, sf;
        sa.is_infinite = true;
        sa.remaining_us = ~0ULL;
        sb.remaining_us = 10;
        sc.remaining_us = 40;
        sd.remaining_us = 25;
        se.remaining_us = 15;
        sf.remaining_us = 30;

        SchedNode* r = nullptr;
        cartesianPush(r, nullptr, &sa);
        cartesianPush(r, &sa, &sb);
        cartesianPush(r, &sb, &sc);
        cartesianPush(r, &sc, &sd);
        cartesianPush(r, &sd, &se);
        cartesianPush(r, &se, &sf);

        // Pending lazy_delta on root before non-root intermediate split at sd
        r->lazy_delta = 5;
        SchedNode* right = cartesianSplitAt(r, &sd, 3);
        // Left tree: {sa(inf), sb(5), sc(35)}, root = sb
        if (r != &sb || sb.cartesian_parent != nullptr) return 24;
        if (sb.cartesian_left != &sa || sa.cartesian_parent != &sb) return 25;
        if (sb.cartesian_right != &sc || sc.cartesian_parent != &sb) return 26;
        if (sb.get_effective_remaining() != 5 || sc.get_effective_remaining() != 35) return 27;
        // Right tree: {se(10, lazy=3 -> eff=7), sf(30, lazy=5 pending on sf + 3 on se)}, root = se
        if (right != &se || se.cartesian_parent != nullptr) return 28;
        if (se.cartesian_left != nullptr || se.cartesian_right != &sf || sf.cartesian_parent != &se) return 29;
        if (se.get_effective_remaining() != 7 || se.lazy_delta != 3 || sf.lazy_delta != 5) return 30;
        cartesianPushDown(right);
        if (se.remaining_us != 7 || se.lazy_delta != 0 || sf.get_effective_remaining() != 22) return 37;
        if (sd.remaining_us != 20 || sd.lazy_delta != 0) return 31;
        if (sd.cartesian_parent != nullptr || sd.cartesian_left != nullptr || sd.cartesian_right != nullptr) return 32;

        // Split at leaf sf
        SchedNode* r_leaf = cartesianSplitAt(right, &sf, 0);
        if (r_leaf != nullptr || right != &se || se.cartesian_right != nullptr) return 33;
        if (sf.remaining_us != 22 || sf.cartesian_parent != nullptr) return 34;

        // Split at leftmost non-root sa
        SchedNode* r_left = cartesianSplitAt(r, &sa, 0);
        if (r != nullptr || r_left != &sb || sb.cartesian_left != nullptr || sb.cartesian_parent != nullptr) return 35;
        if (sb.cartesian_right != &sc || sc.cartesian_parent != &sb) return 36;
    }

    return 0;
}

} // namespace oz
