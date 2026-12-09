"""Re-apply the hand edits that live inside generated code (TU 1.5 addresses).
Idempotent; run after every `tools.recomp` regeneration of src/recomp/gen.

1. Timing routine 0x0012DBF0 (1.0: 0x0012B0E0): optional RECOMP_HALO2_SINGLE_VBLANK
   override before `MEM16(0x4F2C88) = LO16(eax)` (1.0 data words 0x4E63B8/BA).
2. Switch at 0x0019397D (table 0x00193A0C; 1.0: 0x00190B65 / 0x00190BF4): the lifter
   stops at the first zero entry and misses the 4 live cases at index 12-15
   (0x1939D8/E1/EA/F3, which store 12..15). Same hand extension as 1.0 recomp_0038.c.
"""
import re, sys
from pathlib import Path
gen = Path(__file__).resolve().parents[1] / "src" / "recomp" / "gen"

def patch(path, old, new, marker):
    s = path.read_text(encoding="utf-8")
    if marker in s:
        print(f"{path.name}: already patched ({marker})"); return
    if s.count(old) != 1:
        sys.exit(f"{path.name}: anchor found {s.count(old)} times, regenerate/inspect")
    path.write_text(s.replace(old, new), encoding="utf-8"); print(f"{path.name}: patched ({marker})")

def find(needle):
    hits = [p for p in gen.glob("recomp_*.c") if needle in p.read_text(encoding="utf-8")]
    if len(hits) != 1: sys.exit(f"{needle!r} found in {len(hits)} files")
    return hits[0]

# 1. single vblank
p = find("    MEM16(0x4F2C88) = LO16(eax);")
patch(p, '#include <math.h>\n', '#include <math.h>\n\nextern int g_halo2_single_vblank;\n', 'extern int g_halo2_single_vblank;')
patch(p, "loc_0012DCB1: ;\n    MEM16(0x4F2C88) = LO16(eax);",
      "loc_0012DCB1: ;\n    /* Native timing override: a frame may target the next 60 Hz vblank.\n"
      "     * The game still derives elapsed time from the actual vblank counter. */\n"
      "    if (g_halo2_single_vblank && LO16(eax) > 1) {\n        SET_LO16(eax, 1);\n        MEM16(0x4F2C8A) = 1;\n    }\n"
      "    MEM16(0x4F2C88) = LO16(eax);", "g_halo2_single_vblank && LO16(eax)")

# 2. switch extension
p = find("MEM32(ecx * 4 + 0x193A0C)")
patch(p, "{ uint32_t _jt = MEM32(ecx * 4 + 0x193A0C); /* switch: 8 entries, 8 targets */",
      "{ uint32_t _jt = MEM32(ecx * 4 + 0x193A0C); /* switch: 12 live entries (hand-extended) */", "12 live entries (hand-extended)")
patch(p, "    if (_jt == 0x001939CFu) goto loc_001939CF;\n",
      "    if (_jt == 0x001939CFu) goto loc_001939CF;\n" + "".join(
          f"    if (_jt == 0x{a:08X}u) goto loc_{a:08X};\n" for a in (0x1939D8, 0x1939E1, 0x1939EA, 0x1939F3)),
      "goto loc_001939D8;")
patch(p, "    MEM32(ebp + -8) = 7;\n    goto loc_001939FA;\n\nloc_001939FA: ;",
      "    MEM32(ebp + -8) = 7;\n    goto loc_001939FA;\n\n" + "".join(
          f"loc_{a:08X}: ;\n    MEM32(ebp + -8) = {v};\n    goto loc_001939FA;\n\n" for a, v in ((0x1939D8, 12), (0x1939E1, 13), (0x1939EA, 14), (0x1939F3, 15)))
      + "loc_001939FA: ;", "loc_001939D8: ;")

# 3. XNet 0x003DE27B (secure address for a service, behind stub 0x003D73F6): the lifter took
#    0x003DE2BA -- the second byte of `jz 0x003DE2FF` at 0x003DE2B9 -- for a function start,
#    so sub_003DE27B stops at 0x003DE2BB and its success path (the code at 0x003DE2BB) never
#    runs: the function returned the lookup pointer, the logon read that as an error, and
#    Xbox Live sign-in ended in 0x80151001 with no packet sent to the security gateway.
#    sub_003DE2BA holds a correct translation of 0x003DE2BB on, after one bogus `inc esp`.
p = find("void sub_003DE2BA(void)")
patch(p, "loc_003DE2BA: ;\n    esp++;\n",
      "loc_003DE2BA: ;\n    /* 0x003DE2BA is mid-instruction (hand fix): the real code starts at\n"
      "     * 0x003DE2BB, reached only as sub_003DE27B's fall-through. */\n",
      "reached only as sub_003DE27B's fall-through")
p = find("void sub_003DE27B(void)")
patch(p, "    if (CMP_EQ(_fa, _fb)) { g_seh_ebp = ebp; sub_003DE2FF(); return; } /* je: equal / zero */\n\n}",
      "    if (CMP_EQ(_fa, _fb)) { g_seh_ebp = ebp; sub_003DE2FF(); return; } /* je: equal / zero */\n"
      "    /* fall through to 0x003DE2BB (hand fix, see sub_003DE2BA) */\n"
      "    g_seh_ebp = ebp; sub_003DE2BA(); return;\n}",
      "fall through to 0x003DE2BB (hand fix")

# 4. Mouse aim (src/h2_mouse.c): an entry hook at the top of sub_0018A300, the function that
#    turns a local player by the look stick's yaw/pitch deltas. The hook adds the mouse's
#    turn to those two stack arguments when the per-player control update calls it.
p = find("void sub_0018A300(void)\n{")
patch(p, "void sub_0018A300(void)\n{\n",
      "void sub_0018A300(void)\n{\n"
      "    extern void sub_0018A300_enter(void);\n"
      "    sub_0018A300_enter();   /* mouse aim (hand hook, src/h2_mouse.c) */\n",
      "sub_0018A300_enter();")

# 5. Mouse aim stays out of Xbox Live (src/h2_mouse.c): entry hooks on the main menu's
#    choices (TU 1.5 addresses, matched by code bytes to the retail functions the Halo 2
#    decompilation documents): Xbox Live turns the mouse off, campaign, split screen and
#    System Link turn it back on.
for va, live in ((0x0023737C, 1), (0x00237324, 0), (0x00237488, 0), (0x00237500, 0)):
    p = find(f"void sub_{va:08X}(void)\n{{")
    patch(p, f"void sub_{va:08X}(void)\n{{\n",
          f"void sub_{va:08X}(void)\n{{\n"
          f"    extern void h2_mouse_live_menu(int live);\n"
          f"    h2_mouse_live_menu({live});   /* main menu choice {va:08X} (hand hook, src/h2_mouse.c) */\n",
          f"main menu choice {va:08X} (hand hook")

# 6. Widescreen 16:10 (src/settings.c): in the camera projection, sub_0002FB50, the
#    Xbox's widescreen mode widens the view by 4/3 (4:3 to 16:9). That factor becomes
#    g_h2_ws_aspect_mul: 4/3 for 16:9 (unchanged), 1.2 for 16:10. The same 4/3 constant
#    (0x46A514) is used elsewhere and is left alone.
p = find("void sub_0002FB50(void)")
patch(p, "    xmm5 = XMM_SCALAR(MEMF(0x46A514)); /* movss */\n    xmm3.f[0] = xmm3.f[0] * xmm5.f[0]; /* mulss */\n",
      "    xmm5 = XMM_SCALAR(MEMF(0x46A514)); /* movss */\n"
      "    { extern float g_h2_ws_aspect_mul;   /* widescreen 16:10 (hand fix, src/settings.c) */\n"
      "      xmm3.f[0] = xmm3.f[0] * g_h2_ws_aspect_mul; }\n",
      "widescreen 16:10 (hand fix, src/settings.c)")

# 7. True widescreen (src/settings.c): the camera projection, sub_0002FB50, computes the
#    view's aspect (width / height) at 0x0002FC34; it is multiplied by g_h2_wide_fov
#    (1.333 for 16:9, 1.2 for 16:10, 1 for 4:3), so the 3D view sees more at the sides
#    while the game stays in its 4:3 mode (HUD, menus and split screen unchanged).
p = find("void sub_0002FB50(void)")
patch(p, "    xmm3.f[0] = xmm3.f[0] / MEMF(eax + 0x14); /* divss */\n",
      "    xmm3.f[0] = xmm3.f[0] / MEMF(eax + 0x14); /* divss */\n"
      "    { extern float g_h2_wide_fov;   /* true widescreen (hand fix, src/settings.c) */\n"
      "      xmm3.f[0] = xmm3.f[0] * g_h2_wide_fov; }\n",
      "true widescreen (hand fix, src/settings.c)")

# 8. Switch at 0x002346F7 in sub_002346D9 (table 0x0023487D, index = arg - 0xE446): the table
#    has 16 cases, 8 zero slots, then a live 25th slot (index 24 -> 0x0023473D, `or dl, 0FFh`).
#    The lifter stops at the first zero slot, so index 24 fell to RECOMP_ITAIL ("[ICALL] Failed
#    to resolve VA 0x0023473D"), which returned with the 0x220-byte frame still on the stack and
#    crashed soon after (seen once in a System Link Slayer match).
p = find("    if (_jt == 0x00234739u) goto loc_00234739;\n")
patch(p, "    if (_jt == 0x00234739u) goto loc_00234739;\n",
      "    if (_jt == 0x00234739u) goto loc_00234739;\n"
      "    if (_jt == 0x0023473Du) goto loc_0023473D; /* slot 24 (hand-extended) */\n",
      "goto loc_0023473D; /* slot 24 (hand-extended)")
patch(p, "loc_00234739: ;\n    SET_LO8(edx, 0xF);\n    goto loc_00234740;\n\nloc_00234740: ;",
      "loc_00234739: ;\n    SET_LO8(edx, 0xF);\n    goto loc_00234740;\n\n"
      "loc_0023473D: ;\n    SET_LO8(edx, 0xFF); /* or dl, 0FFh (hand-extended slot 24) */\n\n"
      "loc_00234740: ;", "or dl, 0FFh (hand-extended slot 24)")

# 9. Switch at 0x002445D3 (table 0x002446B0, index = MEM32(esi + 0xC14) - 1): 4 cases, 2 zero
#    slots, then slots 6-8 (0x002445ED `shr eax, 6`, 0x002445F2 `shr eax, 7`, 0x002445DF).
#    Same lifter stop at the first zero slot as patch 8; 0x002445ED/F2 had no translation.
#    (The similar table at 0x0021D498 needs nothing: its extra slots were lifted as small
#    functions, sub_0021D471/489/48F, which RECOMP_ITAIL finds.)
p = find("MEM32(esi * 4 + 0x2446B0)")
patch(p, "    if (_jt == 0x002445E8u) goto loc_002445E8;\n",
      "    if (_jt == 0x002445E8u) goto loc_002445E8;\n"
      "    if (_jt == 0x002445EDu) goto loc_002445ED; /* slot 6 (hand-extended) */\n"
      "    if (_jt == 0x002445F2u) goto loc_002445F2; /* slot 7 (hand-extended) */\n",
      "goto loc_002445ED; /* slot 6 (hand-extended)")
patch(p, "    eax = (uint32_t)(eax) >> ((2) & 31u);\n"
         "    _fa = (uint32_t)(eax) & 0xFFFFFFFFu; _fas = (int32_t)(int32_t)(_fa); /* shift result */\n"
         "    goto loc_002445F5;\n\nloc_002445F5: ;",
      "    eax = (uint32_t)(eax) >> ((2) & 31u);\n"
      "    _fa = (uint32_t)(eax) & 0xFFFFFFFFu; _fas = (int32_t)(int32_t)(_fa); /* shift result */\n"
      "    goto loc_002445F5;\n\n"
      "loc_002445ED: ;   /* shr eax, 6 (hand-extended slot 6) */\n"
      "    eax = (uint32_t)(eax) >> 6;\n    goto loc_002445F5;\n\n"
      "loc_002445F2: ;   /* shr eax, 7 (hand-extended slot 7) */\n"
      "    eax = (uint32_t)(eax) >> 7;\n\n"
      "loc_002445F5: ;", "shr eax, 6 (hand-extended slot 6)")

# 10. Test switch RECOMP_HALO2_UNLOCK_LEVELS (src/main.c): sub_0019337D (1.0 0x190565) gives the
#     highest campaign level any signed-in profile has reached; Select Level lists up to it and a
#     custom-game map list compares against it. With the switch on it answers 0x7FFF (every level).
#     It is a cdecl function with no arguments, so the hook returns before its prologue.
p = find("void sub_0019337D(void)\n{")
patch(p, "void sub_0019337D(void)\n{\n",
      "void sub_0019337D(void)\n{\n"
      "    extern int g_halo2_unlock_levels;   /* test switch (hand hook, src/main.c) */\n"
      "    if (g_halo2_unlock_levels) { eax = 0x7FFF; esp += 4; return; }\n",
      "extern int g_halo2_unlock_levels;")

# 11. Camera interpolation (src/h2_interp.c): the main loop sub_0012DF60 (1.0 0x12b450) draws the
#     frame with sub_00229C50 (1.0 0x223240) on both of its paths. The hooks around each call put a
#     blended camera position into the per-player view records for the draw and the game's own
#     position back after it.
p = find("PUSH32(esp, 0x0012E16Eu); RECOMP_ABI_CALL(0x00229C50u, sub_00229C50);")
patch(p, '#include <math.h>\n', '#include <math.h>\n\nvoid h2_interp_render_begin(void);\nvoid h2_interp_render_end(void);\n',
      'void h2_interp_render_begin(void);')
for ret in ("0x0012E16Eu", "0x0012E18Cu"):
    call = f"    PUSH32(esp, {ret}); RECOMP_ABI_CALL(0x00229C50u, sub_00229C50); /* call 0x00229C50 */\n"
    patch(p, call, "    h2_interp_render_begin();   /* camera interpolation (hand hook) */\n" + call +
          "    h2_interp_render_end();\n", f"h2_interp_render_begin();   /* camera interpolation (hand hook) */\n    PUSH32(esp, {ret})")

# 11b. Interpolation, after the world update: sub_0013AA50 runs the due 30 Hz ticks; the hook after
#      it runs before the per-frame update (sub_0013A9B0) that places the camera.
patch(p, 'void h2_interp_render_end(void);\n', 'void h2_interp_render_end(void);\nvoid h2_interp_world_updated(void);\n',
      'void h2_interp_world_updated(void);')
call = "    PUSH32(esp, 0x0012E147u); RECOMP_ABI_CALL(0x0013AA50u, sub_0013AA50); /* call 0x0013AA50 */\n"
patch(p, call, call + "    h2_interp_world_updated();   /* interpolation (hand hook) */\n",
      "h2_interp_world_updated();   /* interpolation (hand hook) */")

# 13. Interpolation, the main view: sub_0002B9F0 renders the main view from the camera at eax (and a
#     second copy from its second argument). The hook at its entry blends that camera for a
#     cutscene (src/h2_interp.c).
p13 = find("void sub_0002B9F0(void)\n")
#     Its sixth argument (esp + 0x18 at entry) is the view's frustum bounds, 4 floats (x lo, hi, y lo, hi; NULL: -1..1,
#     sub_0002FB50); a split-screen quarter's are centred there (2026-12-07).
patch(p13, "loc_0002B9F0: ;\n", "loc_0002B9F0: ;\n    h2_interp_view_render(eax, MEM32(esp + 8), MEM32(esp + 0x18));   /* interpolation, split-screen bounds (hand hook) */\n",
      "h2_interp_view_render(eax, MEM32(esp + 8), MEM32(esp + 0x18));")
patch(p13, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_interp_view_render(uint32_t camera, uint32_t camera2, uint32_t bounds);\n",
      "void h2_interp_view_render(uint32_t camera, uint32_t camera2, uint32_t bounds);")

# 14. Centred crosshair (src/h2_interp.c): sub_00174BF0 finishes a director camera (esi) and turns it up from
#     the aim by atan(tan(v/2) k), k at +0x40/+0x44. The hook at its entry can set k to 0.
p14 = find("void sub_00174BF0(void)\n")
patch(p14, "loc_00174BF0: ;\n", "loc_00174BF0: ;\n    h2_view_camera_finish(esi);   /* centred crosshair (hand hook) */\n",
      "h2_view_camera_finish(esi);")
patch(p14, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_view_camera_finish(uint32_t camera);\n",
      "void h2_view_camera_finish(uint32_t camera);")

# 15. [GAME] log (src/h2_diag.c): sub_00236071 is the base constructor of every menu screen (directly, or
#     through sub_00236EEE); its first argument is the screen's id, kept at +0x70. The hook at its entry logs
#     each screen as it opens.
p15 = find("void sub_00236071(void)\n")
patch(p15, "loc_00236071: ;\n", "loc_00236071: ;\n    h2_diag_screen(MEM32(esp + 4), MEM32(esp + 8));   /* [GAME] log (hand hook) */\n",
      "h2_diag_screen(MEM32(esp + 4), MEM32(esp + 8));")
patch(p15, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_diag_screen(uint32_t id, uint32_t arg2);\n",
      "void h2_diag_screen(uint32_t id, uint32_t arg2);")

# 12. Camera interpolation, the copies: every render pass copies a view (0x1D dwords) into the
#     render camera 0x4C65C0 with rep movsd, then builds its view matrix (0x4C6634) from it. The
#     hook after each copy moves the camera to the frame's blended position (src/h2_interp.c); the
#     view record itself is filled inside the draw, after the hooks of patch 11 run.
copy_head = "    edi = 0x4C65C0;\n    { uint64_t _n = (uint64_t)ecx * 4u;\n"
copy_tail = "    ecx = 0; } /* rep movsd */\n"
hook = "    h2_interp_camera_copied();   /* camera interpolation (hand hook) */\n"
for path in sorted(gen.glob("recomp_*.c")):
    s = path.read_text(encoding="utf-8")
    if copy_head not in s:
        continue
    out, pos, n = [], 0, 0
    while True:
        i = s.find(copy_head, pos)
        if i < 0:
            out.append(s[pos:]); break
        j = s.index(copy_tail, i) + len(copy_tail)
        out.append(s[pos:j])
        if not s.startswith(hook, j):
            out.append(hook); n += 1
        pos = j
    if n:
        s = "".join(out)
        if "void h2_interp_camera_copied(void);" not in s:
            s = s.replace("#include <math.h>\n", "#include <math.h>\n\nvoid h2_interp_camera_copied(void);\n", 1)
        path.write_text(s, encoding="utf-8")
        print(f"{path.name}: patched (camera copy hook x{n})")
    else:
        print(f"{path.name}: already patched (camera copy hook)")

# 14. Interpolation, the first-person model: inside the main view, sub_0003D2B0 has sub_00168DED
#     build the local player's first-person node sets (up to 4 x (12-byte header + 64 nodes) at
#     0x4CE3F8, count to 0x4CE3F4) from the view's camera. Their animation steps at 30 Hz; the hook
#     after the build blends them in the camera's space (src/h2_interp.c).
p14 = find("void sub_0003D2B0(void)\n")
patch(p14, "loc_0003D35F: ;\n    MEM32(0x4CE3F4) = eax;\n",
      "loc_0003D35F: ;\n    MEM32(0x4CE3F4) = eax;\n    h2_interp_first_person(0x4CE3F8, eax);   /* interpolation (hand hook) */\n",
      "h2_interp_first_person(0x4CE3F8, eax);")
patch(p14, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_interp_first_person(uint32_t sets, uint32_t count);\n",
      "void h2_interp_first_person(uint32_t sets, uint32_t count);")

# 15. Re-poses between ticks: inside the main view, sub_0002B970 (retail 0x2b990) sets up the view's
#     visible objects and re-poses some cutscene characters itself, mostly on frames with no new
#     tick, which the Xbox (one draw a tick) never showed. Hooks around the call put changed node
#     blocks back on such frames (src/h2_interp.c, h2_interp_view_objects).
p15 = find("void sub_0002B9F0(void)\n")
call15 = "    PUSH32(esp, 0x0002BC57u); RECOMP_ABI_CALL(0x0002B970u, sub_0002B970); /* call 0x0002B970 */\n"
patch(p15, call15, "    h2_interp_view_objects(0);   /* re-pose guard (hand hook) */\n" + call15 +
      "    h2_interp_view_objects(1);   /* re-pose guard (hand hook) */\n", "h2_interp_view_objects(0);")
patch(p15, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_interp_view_objects(int after);\n",
      "void h2_interp_view_objects(int after);")

# 16. D3D's PFB flush kick (sub_00404EC0, the XDK KickOff wait): it sets 0x100410 bit 16 and spins
#     until the "GPU" clears it. Our pushbuffer thread clears it, so the spin burned a whole core
#     (47% of the game thread in Outskirts, 2026-11-26) that weak PCs need for that thread. With
#     RECOMP_PFB_FLUSH_WAIT=1 (main.c default) it waits on the toolkit's acknowledgement event
#     instead (nv2a_pfb_flush.c); =0 keeps the original spin.
p16 = find("void sub_00404EC0(void)\n")
patch(p16, "    MEM32(eax + 0x100410) = ecx;\n\nloc_00404EE0: ;\n",
      "    MEM32(eax + 0x100410) = ecx;\n"
      "    if (xbox_Nv2aPfbFlushWait()) { esp += 4; return; }   /* event wait (hand hook) */\n\nloc_00404EE0: ;\n",
      "xbox_Nv2aPfbFlushWait()) { esp += 4; return; }")
patch(p16, "#include <math.h>\n", "#include <math.h>\n\nint xbox_Nv2aPfbFlushWait(void);\n",
      "int xbox_Nv2aPfbFlushWait(void);")

# 17. The frame's vblank wait (src/main.c h2_vblank_wait): sub_0012DDF0 spins at 0x0012DE40 until
#     the 64-bit vblank count at 0x4922D0 reaches eax:ecx, the frame's target -- the game thread
#     busy for all of every frame's slack (21% of it in the Outskirts intro, 2026-11-27). The hook
#     waits on an event the vblank callback (sub_00014260, which counts) now signals; the loop
#     then finds the count reached and leaves. RECOMP_HALO2_VBLANK_WAIT=0 keeps the spin.
p17 = find("void sub_0012DDF0(void)\n")
patch(p17, "loc_0012DE3E: ;\n    edi = edi;\n\nloc_0012DE40: ;\n",
      "loc_0012DE3E: ;\n    edi = edi;\n\nloc_0012DE40: ;\n"
      "    h2_vblank_wait(ecx, eax);   /* event wait for the target vblank (hand hook) */\n",
      "h2_vblank_wait(ecx, eax);")
patch(p17, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_vblank_wait(uint32_t target_lo, uint32_t target_hi);\n",
      "void h2_vblank_wait(uint32_t target_lo, uint32_t target_hi);")
p17b = find("void sub_00014260(void)\n")
patch(p17b, "    MEM32(0x4922D0) = edx;\n    MEM32(0x4922D4) = esi;\n",
      "    MEM32(0x4922D0) = edx;\n    MEM32(0x4922D4) = esi;\n"
      "    h2_vblank_signal();   /* wakes h2_vblank_wait (hand hook) */\n",
      "h2_vblank_signal();   /* wakes")
patch(p17b, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_vblank_signal(void);\n",
      "void h2_vblank_signal(void);")

# 18. Call profiling of indirect calls (debug builds with RECOMP_CALL_PROFILE, e.g. the issue #6 trace build):
#     direct calls already report through RECOMP_ABI_CALL; this has every RECOMP_ICALL* macro (vtables, function
#     pointers) report its target too. Compiles to nothing without RECOMP_CALL_PROFILE.
p18 = gen / "recomp_types.h"
s18 = p18.read_text(encoding="utf-8")
if "RECOMP_ICALL_PROFILE(_va)" not in s18:
    old18 = "    g_icall_count++; \\\n"
    if s18.count(old18) < 1:
        sys.exit("recomp_types.h: g_icall_count anchor missing, regenerate/inspect")
    s18 = s18.replace(old18, "    g_icall_count++; RECOMP_ICALL_PROFILE(_va); \\\n")
    hdr = ("#ifdef RECOMP_CALL_PROFILE\n#define RECOMP_ICALL_PROFILE(va) recomp_call_profile_hit(va)\n#else\n"
           "#define RECOMP_ICALL_PROFILE(va) ((void)0)\n#endif\n")
    anchor = "#define RECOMP_ICALL(xbox_va) do { \\\n"
    if s18.count(anchor) != 1:
        sys.exit("recomp_types.h: RECOMP_ICALL anchor missing, regenerate/inspect")
    s18 = s18.replace(anchor, hdr + anchor)
    p18.write_text(s18, encoding="utf-8"); print("recomp_types.h: patched (RECOMP_ICALL_PROFILE)")
else:
    print("recomp_types.h: already patched (RECOMP_ICALL_PROFILE)")

# 19. Campaign co-op over System Link, debug experiment (src/h2_coop.c, off unless RECOMP_COOP_SYNC=1):
#     the host/client switch picks the lockstep branch from the world type it reads at entry
#     (sub_0006C590 become host: type 3; sub_0006C4D0 become client: type 2), and every new map's game
#     options pass through sub_0013A780 (arg at esp+4), where a multiplayer start can become a campaign one.
p19 = find("void sub_0006C4D0(void)\n")
patch(p19, "    esi = eax;\n    eax = MEM32(esi + 8);\n    ebp = MEM32(esi);\n",
      "    esi = eax;\n    eax = h2_coop_world_type(MEM32(esi + 8), 0);   /* co-op experiment (hand hook) */\n    ebp = MEM32(esi);\n",
      "eax = h2_coop_world_type(MEM32(esi + 8), 0);")
patch(p19, "    esi = eax;\n    ecx = MEM32(esi + 8);\n    _cf = 0; /* xor clears CF */\n    SET_LO8(eax, 0); /* xor self */\n",
      "    esi = eax;\n    ecx = h2_coop_world_type(MEM32(esi + 8), 1);   /* co-op experiment (hand hook) */\n"
      "    _cf = 0; /* xor clears CF */\n    SET_LO8(eax, 0); /* xor self */\n",
      "ecx = h2_coop_world_type(MEM32(esi + 8), 1);")
patch(p19, "#include <math.h>\n", "#include <math.h>\n\nuint32_t h2_coop_world_type(uint32_t type, int becoming_host);\n",
      "uint32_t h2_coop_world_type(uint32_t type, int becoming_host);")
p19b = find("void sub_0013A780(void)\n")
patch(p19b, "loc_0013A780: ;\n    PUSH32(esp, esi);\n",
      "loc_0013A780: ;\n    h2_coop_options(MEM32(esp + 4));   /* co-op experiment (hand hook) */\n    PUSH32(esp, esi);\n",
      "h2_coop_options(MEM32(esp + 4));")
patch(p19b, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_options(uint32_t va);\n",
      "void h2_coop_options(uint32_t va);")
#     sub_00191580 (main game change; options in eax) runs earlier, before the next map's cache is loaded,
#     so the rewrite there makes the game load the campaign map instead of the lobby's.
p19c = find("void sub_00191580(void)\n")
patch(p19c, "loc_00191580: ;\n    PUSH32(esp, ebx);\n    ebx = eax;\n",
      "loc_00191580: ;\n    h2_coop_options(eax);   /* co-op experiment (hand hook) */\n    PUSH32(esp, ebx);\n    ebx = eax;\n",
      "h2_coop_options(eax);   /* co-op")
patch(p19c, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_options(uint32_t va);\n",
      "void h2_coop_options(uint32_t va);")

# 20. Co-op experiment, part 2 (src/h2_coop.c): the System Link lobby can already switch to a co-op game
#     (Game Setup), but sub_00194ABC's start check counts the party (esi) and the players on this machine
#     (ebx) and wants exactly 2 local players and no remote ones; otherwise status 7, "Playing a co-op
#     campaign requires 2 players on a single Xbox console". With RECOMP_COOP_SYNC the hook accepts 2
#     players on any machines. sub_00069FF0 sets the simulation world type (+8); the hook after it logs it.
p20 = find("void sub_00194ABC(void)\n")
patch(p20, "loc_00194C04: ;\n",
      "loc_00194C04: ;\n    { int _ca = h2_coop_allow_players(esi, ebx); if (_ca > 0) goto loc_00194CB8; if (_ca < 0) goto loc_00194CB1; }   /* co-op (hand hook; -1: bots, player builds) */\n",
      "h2_coop_allow_players(esi, ebx)")
patch(p20, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_allow_players(uint32_t total, uint32_t local);\n",
      "int h2_coop_allow_players(uint32_t total, uint32_t local);")
# 20c. Bots play multiplayer only (player builds; 2026-12-09): the co-op check above is not reached when every
#      player is on this PC (a human and a bot started co-op Outskirts on hpvictus), so the status the function
#      returns is checked at its common exit too: ready (9 / 0xA) in a campaign lobby with a local bot -> 7.
patch(p20, "loc_00194CF8: ;\n    eax = MEM32(ebp + -4);\n",
      "loc_00194CF8: ;\n    MEM32(ebp + -4) = h2_coop_start_status(MEM32(ebp + -4));   /* hand hook: bots play multiplayer only */\n    eax = MEM32(ebp + -4);\n",
      "h2_coop_start_status(MEM32(ebp + -4))")
patch(p20, "#include <math.h>\n", "#include <math.h>\n\nuint32_t h2_coop_start_status(uint32_t status);\n",
      "uint32_t h2_coop_start_status(uint32_t status);")
# 20d. The lobby's status text (sub_0025620D) asks sub_00194ABC too and shows status 7 as "Playing a co-op campaign
#      requires 2 players on a single Xbox console". With System Link co-op on that is wrong (the user, 2026-12-09:
#      "remove this message since coop will work over system link"): in a campaign lobby the text uses 9 ("Waiting
#      for you to start the game") instead. Only the text: START GAME still asks sub_00194ABC itself.
p20d = find("void sub_0025620D(void)\n")
patch(p20d, "loc_0025625F: ;\n    ecx = eax;\n",
      "loc_0025625F: ;\n    eax = h2_coop_lobby_text_status(eax);   /* hand hook: no \"single Xbox\" co-op text with System Link co-op */\n    ecx = eax;\n",
      "h2_coop_lobby_text_status(eax)")
patch(p20d, "#include <math.h>\n", "#include <math.h>\n\nuint32_t h2_coop_lobby_text_status(uint32_t status);\n",
      "uint32_t h2_coop_lobby_text_status(uint32_t status);")
p20b = find("void sub_00069FF0(void)\n")
patch(p20b, "loc_0006A037: ;\n    SET_LO8(eax, MEM8(0x51D048));\n",
      "loc_0006A037: ;\n    h2_coop_world_set(MEM32(esi + 8));   /* co-op experiment (hand hook) */\n    SET_LO8(eax, MEM8(0x51D048));\n",
      "h2_coop_world_set(MEM32(esi + 8));")
patch(p20b, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_world_set(uint32_t type);\n",
      "void h2_coop_world_set(uint32_t type);")
#     Diagnostics for the co-op start (only print with the switch on): sub_0005AED0 sets the lobby's life-cycle
#     state (edi, kept at session +0x4980), sub_00069B40 aborts the network simulation; both log their caller.
p20c = find("void sub_0005AED0(void)\n")
patch(p20c, "loc_0005AED0: ;\n",
      "loc_0005AED0: ;\n    h2_coop_trace(\"life-cycle state\", MEM32(esi + 0x4980), edi, MEM32(esp));   /* co-op experiment (hand hook) */\n",
      "h2_coop_trace(\"life-cycle state\"")
patch(p20c, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);")
p20d = find("void sub_00069B40(void)\n")
patch(p20d, "loc_00069B40: ;\n    PUSH32(esp, esi);\n",
      "loc_00069B40: ;\n    h2_coop_trace(\"simulation abort\", MEM32(MEM32(0x4DC04C) + 8), MEM8(0x4DC042), MEM32(esp));   /* co-op experiment (hand hook) */\n    PUSH32(esp, esi);\n",
      "h2_coop_trace(\"simulation abort\"")
patch(p20d, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);")
#     The second single-console rule: sub_000728B0 (builds the game options from the session at the end of the
#     countdown) fails a campaign start when the session has more than one machine ([session + 0x54] > 1, at
#     0x00072AD5), and the lobby goes back to pre-game. With RECOMP_COOP_SYNC more machines pass. The co-op
#     lobby already picks the lockstep simulation itself (session +0x4DAC = 1 -> network mode 2/3).
p20e = find("void sub_000728B0(void)\n")
patch(p20e, "loc_00072AD5: ;\n",
      "loc_00072AD5: ;\n    if (h2_coop_allow_machines(edx)) goto loc_00072ADE;   /* co-op experiment (hand hook) */\n",
      "h2_coop_allow_machines(edx)")
patch(p20e, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_allow_machines(uint32_t machines);\n",
      "int h2_coop_allow_machines(uint32_t machines);")
#     More co-op diagnostics: the host drops the remote player from the party when the campaign starts. The two
#     party writers besides the add (sub_00060F40, sub_0005D870) log their caller.
p20f = find("void sub_00060F40(void)\n")
patch(p20f, "loc_00060F40: ;\n    PUSH32(esp, ebp);\n    ebp = MEM32(esp + 8);\n",
      "loc_00060F40: ;\n    h2_coop_trace(\"party writer 60F40\", MEM32(esp + 4), MEM32(esp + 8), MEM32(esp));   /* co-op experiment (hand hook) */\n"
      "    PUSH32(esp, ebp);\n    ebp = MEM32(esp + 8);\n", "h2_coop_trace(\"party writer 60F40\"")
patch(p20f, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);")
p20g = find("void sub_0005D870(void)\n")
patch(p20g, "loc_0005D870: ;\n    PUSH32(esp, ebp);\n    ebp = esp;\n",
      "loc_0005D870: ;\n    h2_coop_trace(\"party writer 5D870\", MEM32(esp + 4), MEM32(esp + 8), MEM32(esp));   /* co-op experiment (hand hook) */\n"
      "    PUSH32(esp, ebp);\n    ebp = esp;\n", "h2_coop_trace(\"party writer 5D870\"")
#     sub_00060B60 removes a whole machine (ebx) from the session; at the co-op start the host removes the joined PC.
#     The hook logs a rough backtrace (code addresses found on the guest stack).
p20h = find("void sub_00060B60(void)\n")
patch(p20h, "loc_00060B60: ;\n",
      "loc_00060B60: ;\n    h2_coop_backtrace(\"remove machine\", ebx, esp);   /* co-op experiment (hand hook) */\n",
      "h2_coop_backtrace(\"remove machine\"")
patch(p20h, "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\nvoid h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);\n",
      "void h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);")
#     ... and at sub_00191580 (game change): who starts the game on a joined PC (multiplayer vs co-op).
patch(p19c, "    h2_coop_options(eax);   /* co-op experiment (hand hook) */\n",
      "    h2_coop_options(eax);   /* co-op experiment (hand hook) */\n    h2_coop_backtrace(\"game change\", MEM32(eax), esp);   /* co-op experiment (hand hook) */\n",
      "h2_coop_backtrace(\"game change\"")
patch(p19c, "void h2_coop_options(uint32_t va);\n", "void h2_coop_options(uint32_t va);\nvoid h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);\n",
      "void h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);")
patch(p19b, "    h2_coop_options(MEM32(esp + 4));   /* co-op experiment (hand hook) */\n",
      "    h2_coop_options(MEM32(esp + 4));   /* co-op experiment (hand hook) */\n    h2_coop_backtrace(\"map load\", MEM32(MEM32(esp + 4)), esp);   /* co-op experiment (hand hook) */\n",
      "h2_coop_backtrace(\"map load\"")
patch(p19b, "void h2_coop_options(uint32_t va);\n", "void h2_coop_options(uint32_t va);\nvoid h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);\n",
      "void h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);")
#     ... and sub_000728B0 itself: its entry (backtrace) and its failure exit (ok flag [esp+0xE], simulation
#     type [esp+0x20], level [esp+0x24]).
patch(p20e, "loc_000728B0: ;\n    PUSH32(esp, ebp);\n    ebp = esp;\n",
      "loc_000728B0: ;\n    h2_coop_backtrace(\"game start from session\", MEM32(edx + 0x741C), esp);   /* co-op experiment (hand hook) */\n"
      "    PUSH32(esp, ebp);\n    ebp = esp;\n", "h2_coop_backtrace(\"game start from session\"")
patch(p20e, "loc_00072C70: ;\n    SET_LO8(eax, MEM8(esp + 0xF));\n",
      "loc_00072C70: ;\n    h2_coop_trace(\"game start from session failed: ok flag, simulation type\", MEM8(esp + 0xE), MEM32(esp + 0x20), MEM32(esp + 0x24));   /* co-op experiment (hand hook) */\n"
      "    SET_LO8(eax, MEM8(esp + 0xF));\n", "game start from session failed")
patch(p20e, "int h2_coop_allow_machines(uint32_t machines);\n",
      "int h2_coop_allow_machines(uint32_t machines);\nvoid h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);\n"
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n")
#     ... and the generic session send sub_00079CD0 (eax peer, [esp+0xC] message type, [esp+0x10] size): which
#     messages the host sends around the co-op start (0x21 parameters-update ... 0x2A synchronous-gamestate).
p20i = find("void sub_00079CD0(void)\n")
patch(p20i, "loc_00079CD0: ;\n",
      "loc_00079CD0: ;\n    h2_coop_send(eax, MEM32(esp + 0xC), MEM32(esp + 0x10));   /* co-op experiment (hand hook) */\n",
      "h2_coop_send(eax, MEM32(esp + 0xC)")
patch(p20i, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_send(uint32_t peer, uint32_t type, uint32_t size);\n",
      "void h2_coop_send(uint32_t peer, uint32_t type, uint32_t size);")
#     ... and the parameters-update decoder sub_00096C80 (0x21, applied by joined PCs): a wrapper logs its result.
p20j = find("loc_00096C80: ;\n")
s20j = p20j.read_text(encoding="utf-8")
if "sub_00096C80_orig" not in s20j:
    if s20j.count("void sub_00096C80(void)\n{") != 1:
        sys.exit(p20j.name + ": sub_00096C80 definition anchor missing")
    s20j = s20j.replace("void sub_00096C80(void)\n{", "static void sub_00096C80_orig(void);\n"
        "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n"
        "void sub_00096C80(void)   /* co-op experiment (hand hook): log the decode result */\n"
        "{\n    uint32_t ret = MEM32(esp);\n    sub_00096C80_orig();\n    h2_coop_trace(\"parameters-update decode\", LO8(eax), 0, ret);\n}\n"
        "static void sub_00096C80_orig(void)\n{", 1)
    p20j.write_text(s20j, encoding="utf-8"); print(p20j.name + ": patched (sub_00096C80_orig)")
else:
    print(p20j.name + ": already patched (sub_00096C80_orig)")
#     ... and sub_0005E290 (builds the new session parameters from a received delta): the delta's base counter
#     ([delta+0xC], -1 = full) must equal the session's (+0x4978); log base, local and the new counter ([delta+8]).
p20k = find("void sub_0005E290(void)\n")
patch(p20k, "loc_0005E290: ;\n",
      "loc_0005E290: ;\n    h2_coop_trace(\"parameters delta: base, local counter\", MEM32(MEM32(esp + 8) + 0xC), MEM32(MEM32(esp + 4) + 0x4978), MEM32(MEM32(esp + 8) + 8));   /* co-op experiment (hand hook) */\n",
      "parameters delta: base, local counter")
patch(p20k, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n")
#     ... and where a received parameters-update (0x21) can be dropped before the apply: the dispatcher's
#     connection state test ([eax+0x54] == 5, at 0x00099650) and the sender check sub_00060330 (al, at 0x0009A0EC).
p20l = find("loc_00099650: ;\n")
patch(p20l, "loc_00099650: ;\n",
      "loc_00099650: ;\n    h2_coop_trace(\"parameters-update received: connection state\", MEM32(eax + 0x54), 5, 0);   /* co-op experiment (hand hook) */\n",
      "parameters-update received: connection state")
patch(p20l, "loc_0009A0EC: ;\n",
      "loc_0009A0EC: ;\n    h2_coop_trace(\"parameters-update sender check\", LO8(eax), 1, 0);   /* co-op experiment (hand hook) */\n",
      "parameters-update sender check")
patch(p20l, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n")
#     ... and on the receiving side: each message type dispatched (sub_00099370, [esp+4]) and each receive-loop
#     decode failure (sub_0009F8C0 returns al = 0; the loop in sub_0008C550 then drops the rest of the packet).
p20m = find("loc_00099370: ;\n")
patch(p20m, "loc_00099370: ;\n",
      "loc_00099370: ;\n    h2_coop_recv(MEM32(esp + 4));   /* co-op experiment (hand hook) */\n",
      "h2_coop_recv(MEM32(esp + 4));")
patch(p20m, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_recv(uint32_t type);\n", "void h2_coop_recv(uint32_t type);")
p20n = find("loc_0009F8C0: ;\n")
s20n = p20n.read_text(encoding="utf-8")
if "sub_0009F8C0_orig" not in s20n:
    if s20n.count("void sub_0009F8C0(void)\n{") != 1:
        sys.exit(p20n.name + ": sub_0009F8C0 definition anchor missing")
    s20n = s20n.replace("void sub_0009F8C0(void)\n{", "static void sub_0009F8C0_orig(void);\n"
        "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n"
        "void sub_0009F8C0(void)   /* co-op experiment (hand hook): log receive decode failures */\n"
        "{\n    uint32_t ret = MEM32(esp), a1 = MEM32(esp + 4), a2 = MEM32(esp + 8);\n    sub_0009F8C0_orig();\n"
        "    if (!LO8(eax)) h2_coop_trace(\"receive decode failed (args)\", a1, a2, ret);\n}\n"
        "static void sub_0009F8C0_orig(void)\n{", 1)
    p20n.write_text(s20n, encoding="utf-8"); print(p20n.name + ": patched (sub_0009F8C0_orig)")
else:
    print(p20n.name + ": already patched (sub_0009F8C0_orig)")
#     ... with the peer's connection state ([peer+0xA8]) and channel ([peer+0xB4], -1 = the send is dropped).
patch(p20i, "    h2_coop_send(eax, MEM32(esp + 0xC), MEM32(esp + 0x10));   /* co-op experiment (hand hook) */\n",
      "    h2_coop_send(eax, MEM32(esp + 0xC), MEM32(esp + 0x10));   /* co-op experiment (hand hook) */\n"
      "    h2_coop_send_peer(MEM32(esp + 0xC), MEM32(eax * 0x550u + MEM32(esp + 4) + 0xA8), MEM32(eax * 0x550u + MEM32(esp + 4) + 0xB4));\n",
      "h2_coop_send_peer(")
patch(p20i, "void h2_coop_send(uint32_t peer, uint32_t type, uint32_t size);\n",
      "void h2_coop_send(uint32_t peer, uint32_t type, uint32_t size);\nvoid h2_coop_send_peer(uint32_t type, uint32_t state, uint32_t channel);\n",
      "void h2_coop_send_peer(uint32_t type, uint32_t state, uint32_t channel);")
#     ... and the end of a successful map load (sub_00191DF0 at 0x00191E76), to time the host's load.
patch(p19c, "loc_00191E76: ;\n", "loc_00191E76: ;\n    h2_coop_trace(\"map load done\", 0, 0, 0);   /* co-op experiment (hand hook) */\n",
      "h2_coop_trace(\"map load done\"")
patch(p19c, "void h2_coop_options(uint32_t va);\n", "void h2_coop_options(uint32_t va);\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n")
# 21. Co-op over System Link, the start: in the start-game step (sub_000727C0, every frame) the host calls
#     sub_00072840 -> sub_000728B0 and loads the level in the same frame it enters life-cycle 4. A lockstep host
#     then only sends with its game ticks, which wait for the clients, so the "start" parameters never leave and
#     the joined PC times out. With RECOMP_COOP_SYNC the start of a lockstep session waits ~3 s first, while the
#     lobby still sends, so every machine hears it (session = [[esi+8]+0x30], +0x4DAC 1 = lockstep).
p21 = find("void sub_000727C0(void)\n")
patch(p21, "loc_000727F4: ;\n    eax = ebx;\n    ecx = esi;\n",
      "loc_000727F4: ;\n    if (h2_coop_defer_start(MEM32(MEM32(esi + 8) + 0x30), esi, ebx) || h2_coop_hold_start(MEM32(MEM32(esi + 8) + 0x30))) goto loc_000727FD;   /* co-op experiment (hand hook) */\n"
      "    eax = ebx;\n    ecx = esi;\n", "h2_coop_hold_start(")
patch(p21, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_hold_start(uint32_t session);\n", "int h2_coop_hold_start(uint32_t session);")
patch(p21, "int h2_coop_hold_start(uint32_t session);\n",
      "int h2_coop_hold_start(uint32_t session);\nint h2_coop_defer_start(uint32_t session, uint32_t obj, uint32_t arg);\n",
      "int h2_coop_defer_start(uint32_t session, uint32_t obj, uint32_t arg);")
#     Diagnostics: how often the per-frame network update (sub_0006EDF0) runs, logged once a second.
p21b = find("loc_0006EDF0: ;\n")
patch(p21b, "loc_0006EDF0: ;\n", "loc_0006EDF0: ;\n    h2_coop_tick(\"network update\");   /* co-op experiment (hand hook) */\n",
      "h2_coop_tick(\"network update\")")
patch(p21b, "int h2_coop_hold_start(uint32_t session);\n", "int h2_coop_hold_start(uint32_t session);\nvoid h2_coop_tick(const char *what);\n",
      "void h2_coop_tick(const char *what);")
#     Diagnostics: call counts of the lockstep host chain sub_000698D0 -> sub_0006ACA0 -> sub_00089DD0 (sends
#     synchronous-update) -> sub_0008A3D0 (join + game state) / sub_00089790 (view establishment).
for i21, (va21, nm21) in enumerate([("000698D0", "sim"), ("0006ACA0", "synchost"), ("00089DD0", "syncsend"),
                                     ("0008A3D0", "joinsend"), ("00089790", "viewsend")]):
    f21 = find("loc_%s: ;\n" % va21)
    patch(f21, "loc_%s: ;\n" % va21, "loc_%s: ;\n    h2_coop_count(%d, \"%s\");   /* co-op experiment (hand hook) */\n" % (va21, i21 + 1, nm21),
          "h2_coop_count(%d, \"%s\")" % (i21 + 1, nm21))
    patch(f21, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_count(int idx, const char *name);\n",
          "void h2_coop_count(int idx, const char *name);")
# 22. Co-op over System Link, the lockstep host's per-frame work: sub_000695D0 runs sub_000698D0 (for a lockstep
#     host world, type 2: sub_0006ACA0 -> sub_00089DD0, which sends synchronous-update and lets joining clients
#     in with the game state) only when sub_00087200 says so -- its end-of-game flag (+0x84) or a membership
#     change. A multiplayer host does not need it every frame, so the cut co-op path stalls: the joining PC waits on
#     "Connecting to game..." forever. With RECOMP_COOP_SYNC the gate opens every frame for a lockstep host.
p22 = find("loc_00087200: ;\n")
patch(p22, "loc_00087200: ;\n",
      "loc_00087200: ;\n    if (h2_coop_tick_gate(edx)) { SET_LO8(eax, 1); goto loc_0008724A; }   /* co-op experiment (hand hook) */\n",
      "h2_coop_tick_gate(edx)")
patch(p22, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_tick_gate(uint32_t game);\n", "int h2_coop_tick_gate(uint32_t game);")
#     ... and the view establishment: sub_0006B1C0 (host, world state 4), sub_0006B680 / sub_0006B8E0 (per view).
for i21, (va21, nm21) in enumerate([("0006B1C0", "views"), ("0006B680", "viewA"), ("0006B8E0", "viewB"),
                                     ("0006A350", "viewmgr"), ("00086E50", "sync")]):
    f21 = find("loc_%s: ;\n" % va21)
    patch(f21, "loc_%s: ;\n" % va21, "loc_%s: ;\n    h2_coop_count(%d, \"%s\");   /* co-op experiment (hand hook) */\n" % (va21, i21 + 6, nm21),
          "h2_coop_count(%d, \"%s\")" % (i21 + 6, nm21))
    patch(f21, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_count(int idx, const char *name);\n",
          "void h2_coop_count(int idx, const char *name);")
#     ... and what the view manager sees: world (eax) type +8, state +0x18, and the world pointer itself.
p21c = find("loc_0006A350: ;\n")
patch(p21c, "    h2_coop_count(9, \"viewmgr\");   /* co-op experiment (hand hook) */\n",
      "    h2_coop_count(9, \"viewmgr\");   /* co-op experiment (hand hook) */\n    h2_coop_watch(0, \"view manager: world type, state, world\", MEM32(eax + 8), MEM32(eax + 0x18), eax);\n",
      "h2_coop_watch(0, \"view manager")
patch(p21c, "void h2_coop_count(int idx, const char *name);\n",
      "void h2_coop_count(int idx, const char *name);\nvoid h2_coop_watch(int id, const char *what, uint32_t a, uint32_t b, uint32_t c);\n",
      "void h2_coop_watch(int id, const char *what")
#     ... and the host's view creation: sub_00088110 (per machine) -> sub_00088350 -> sub_00069970 (stores the view).
for i21, (va21, nm21) in enumerate([("00088110", "mkviews"), ("00088350", "mkview"), ("00069970", "storeview")]):
    f21 = find("loc_%s: ;\n" % va21)
    patch(f21, "loc_%s: ;\n" % va21, "loc_%s: ;\n    h2_coop_count(%d, \"%s\");   /* co-op experiment (hand hook) */\n" % (va21, i21 + 12, nm21),
          "h2_coop_count(%d, \"%s\")" % (i21 + 12, nm21))
    patch(f21, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_count(int idx, const char *name);\n",
          "void h2_coop_count(int idx, const char *name);")
#     ... and sub_00088350's gates: entry (world ready flag +0x2F, machine eax), past sub_0005B350, past the peer
#     and channel state tests.
p21d = find("loc_00088350: ;\n")
patch(p21d, "    h2_coop_count(13, \"mkview\");   /* co-op experiment (hand hook) */\n",
      "    h2_coop_count(13, \"mkview\");   /* co-op experiment (hand hook) */\n"
      "    h2_coop_watch(1, \"mkview entry: machine\", eax, 0, 0);\n",
      "mkview entry")
patch(p21d, "loc_0008838A: ;\n", "loc_0008838A: ;\n    h2_coop_count(15, \"mkview_5B350ok\");\n", "mkview_5B350ok")
patch(p21d, "loc_000883C3: ;\n", "loc_000883C3: ;\n    h2_coop_count(11, \"mkview_allok\");\n", "mkview_allok")
patch(p21d, "void h2_coop_count(int idx, const char *name);\n",
      "void h2_coop_count(int idx, const char *name);\nvoid h2_coop_watch(int id, const char *what, uint32_t a, uint32_t b, uint32_t c);\n",
      "void h2_coop_watch(int id, const char *what")
#     ... and every channel close (sub_0008C450: channel esi, reason edi) with a rough backtrace: at the co-op start
#     the only channel between the two machines closes with reason 12 and never reconnects.
p21e = find("loc_0008C450: ;\n")
patch(p21e, "loc_0008C450: ;\n", "loc_0008C450: ;\n    h2_coop_backtrace(\"channel close, reason\", edi, esp);   /* co-op experiment (hand hook) */\n",
      "h2_coop_backtrace(\"channel close, reason\"")
patch(p21e, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);\n",
      "void h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);")
#     ... and which channel client asks for that close (sub_0008C1C0 loop: client [esp+0x34], its vtable[1]).
patch(p21e, "loc_0008C27C: ;\n",
      "loc_0008C27C: ;\n    h2_coop_trace(\"channel client asks close: client, callback\", MEM32(esp + 0x34), MEM32(MEM32(MEM32(esp + 0x34)) + 4), MEM32(esp + 0x14));   /* co-op experiment (hand hook) */\n",
      "channel client asks close")
patch(p21e, "void h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);\n",
      "void h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp);\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\nvoid h2_coop_backtrace")
#     ... and the receive decode failure that flags the connection (sub_0009F8C0: decoder [edx+0x18] via the
#     message table; 0x0009FBA7 is reached when sub_00092710 or the decoder fails, then [ebp+5] = 1 -> the channel
#     closes with reason 12). Logs the decoder that failed (0 = the header check sub_00092710).
p21f = find("loc_0009FB6C: ;\n")
patch(p21f, "loc_0009FB6C: ;\n", "loc_0009FB6C: ;\n    h2_coop_note_decoder(0);   /* co-op experiment (hand hook) */\n", "h2_coop_note_decoder(0);")
patch(p21f, "    { uint32_t _icall_esp = g_esp;\n    PUSH32(esp, eax);\n    PUSH32(esp, ecx);\n    eax = esp + 0x28;\n",
      "    h2_coop_note_decoder(MEM32(edx + 0x18));   /* co-op experiment (hand hook) */\n"
      "    { uint32_t _icall_esp = g_esp;\n    PUSH32(esp, eax);\n    PUSH32(esp, ecx);\n    eax = esp + 0x28;\n",
      "h2_coop_note_decoder(MEM32(edx + 0x18));")
patch(p21f, "loc_0009FBA7: ;\n", "loc_0009FBA7: ;\n    h2_coop_decode_failed();   /* co-op experiment (hand hook) */\n", "h2_coop_decode_failed();")
patch(p21f, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_note_decoder(uint32_t fn);\nvoid h2_coop_decode_failed(void);\n",
      "void h2_coop_decode_failed(void);")
# 23. Co-op over System Link, the network memory: sub_00191CA0 picks the memory configuration for the next map.
#     A campaign with the multiplayer network modes (options +4 = 4/5) gets configuration 1 (the networked layout:
#     15 channels, sub_00085370); a lockstep campaign (2/3) gets the local campaign layout with ONE channel, so
#     the map load tears down the connection to the other machine (channel close reason 3) and it never comes
#     back. With RECOMP_COOP_SYNC a lockstep campaign gets configuration 1 too.
p23 = find("loc_00191CA0: ;\n")
patch(p23, "loc_00191CA0: ;\n",
      "loc_00191CA0: ;\n    if (h2_coop_net_memory(esi)) { eax = 1; goto loc_00191CED; }   /* co-op experiment (hand hook) */\n",
      "h2_coop_net_memory(esi)")
patch(p23, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_net_memory(uint32_t options);\n", "int h2_coop_net_memory(uint32_t options);")
#     ... and the lockstep client's update check (sub_0006AD00: world esi, update [edx]): update tick, the world's
#     last tick +0x1214, the join tick +0x1204 (-1 = none), world state +0x18 and flag +0x25.
p23b = find("loc_0006AD00: ;\n")
patch(p23b, "loc_0006AD00: ;\n",
      "loc_0006AD00: ;\n    h2_coop_trace(\"sync update check: update tick, world tick\", MEM32(edx), MEM32(esi + 0x1214), MEM32(esi + 0x1204));   /* co-op experiment (hand hook) */\n"
      "    h2_coop_trace(\"sync update check: world state, flag25\", MEM32(esi + 0x18), MEM8(esi + 0x25), MEM32(esi + 8));\n",
      "sync update check: update tick")
patch(p23b, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n")
# 24. Co-op over System Link, the host's tick budget (sub_0006ABB0): hold it at 0 until a remote view is ready, so the
#     first synchronous update the joining PC sees is tick 0 (see h2_coop_hold_ticks).
#     At loc_0006AC44 every path has its answer in [esp+0x10] and the ready view (or 0) in [esp+0x18], including the
#     early exit when no remote view exists yet, so the hold covers the host's very first tick.
p24 = find("loc_0006AC44: ;\n")
patch(p24, "loc_0006AC44: ;\n    edx = esp + 0x18;\n",
      "loc_0006AC44: ;\n    if (h2_coop_hold_ticks(edi, MEM32(esp + 0x18))) MEM32(esp + 0x10) = 0;   /* co-op experiment (hand hook) */\n    edx = esp + 0x18;\n",
      "h2_coop_hold_ticks(edi, MEM32(esp + 0x18))")
patch(p24, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_hold_ticks(uint32_t world, uint32_t ready_view);\n", "int h2_coop_hold_ticks(uint32_t world")
#     The first ticks come before sub_000694B0 consults sub_0006ABB0 ([0x4DC040] is still clear), so hold there too.
p24e = find("loc_000694B0: ;\n")
patch(p24e, "loc_000694B0: ;\n    MEM8(edx) = 0;\n",
      "loc_000694B0: ;\n    MEM8(edx) = 0;\n    if (h2_coop_hold_early()) { eax = 0; goto loc_000694D6; }   /* co-op experiment (hand hook) */\n",
      "h2_coop_hold_early()")
patch(p24e, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_hold_early(void);\n", "int h2_coop_hold_early(void);")
#     ... the client's desync check (sub_000696D0, esi = the next update, ecx = world): tick vs world+0x28, game time
#     (+0x4040) vs [[0x51DF54]+8], random seed (+0x4044) vs [[0x4F3CD8]].
p24f = find("loc_00069732: ;\n")
patch(p24f, "loc_00069732: ;\n    MEM8(ecx + 0x2C) = 1;\n",
      "loc_00069732: ;\n"
      "    h2_coop_trace(\"desync: update tick, world next tick\", MEM32(esi), MEM32(ecx + 0x28), 0);   /* co-op experiment (hand hook) */\n"
      "    h2_coop_trace(\"desync: update game time, local\", MEM32(esi + 0x4040), MEM32(MEM32(0x51DF54) + 8), 0);\n"
      "    h2_coop_trace(\"desync: update seed, local\", MEM32(esi + 0x4044), MEM32(MEM32(0x4F3CD8)), 0);\n"
      "    if (!h2_coop_resync_desync(esi)) MEM8(ecx + 0x2C) = 1;   /* auto resync: the client asks the host for its checkpoint */\n",
      "desync: update tick")
patch(p24f, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n",
      "void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\n")
patch(p24f, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_resync_desync(uint32_t update);\n", "int h2_coop_resync_desync(uint32_t update);")
#     ... seed watch: mark the game tick (sub_0013AAC0 entry .. after its sub_000698D0 call).
p24i = find("loc_0013AAC0: ;\n")
patch(p24i, "loc_0013AAC0: ;\n    eax = 0x4048;\n",
      "loc_0013AAC0: ;\n    h2_coop_tick_begin();   /* co-op experiment (hand hook) */\n    eax = 0x4048;\n", "h2_coop_tick_begin();")
patch(p24i, "loc_0013ABCA: ;\n", "loc_0013ABCA: ;\n    h2_coop_tick_end();   /* co-op experiment (hand hook) */\n", "h2_coop_tick_end();")
patch(p24i, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_tick_begin(void);\nvoid h2_coop_tick_end(void);\n", "void h2_coop_tick_begin(void);")
#     ... the synchronous-update message (sub_00098A90 encode: update at [esp+0xC]; sub_00098AB0 decode: update at
#     [esp+0x10] after the decoder call) carries the simulate flag (+4) in bit 30 of the tick (see h2_coop_sync_encode).
p24h = find("loc_00098A90: ;\n")
patch(p24h, "loc_00098A90: ;\n    eax = MEM32(esp + 0xC);\n",
      "loc_00098A90: ;\n    h2_coop_sync_encode(MEM32(esp + 0xC));   /* co-op experiment (hand hook) */\n    eax = MEM32(esp + 0xC);\n",
      "h2_coop_sync_encode(")
patch(p24h, "loc_00098AC1: ;\n    ecx = MEM32(esi + 4);\n",
      "loc_00098AC1: ;\n    h2_coop_sync_decode(MEM32(esp + 0x10));   /* co-op experiment (hand hook) */\n    ecx = MEM32(esi + 4);\n",
      "h2_coop_sync_decode(")
patch(p24h, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_sync_encode(uint32_t update);\nvoid h2_coop_sync_decode(uint32_t update);\n", "void h2_coop_sync_encode(uint32_t update);")
# 25. Co-op restart / revert from the pause menu: only the PC whose menu set main_globals.reset_map (0x556DFE) or the
#     revert flag (0x556DFF) would act, so the worlds part. The main loop's handlers ask h2_coop_main_action first
#     (restart: sub_0012E5A0 just before it resets; revert: sub_0012E540 entry): the host marks the next update so the
#     joining PC does the same before that tick, and the joining PC's own menu requests are dropped (return 1).
p25 = find("loc_0012E5A0: ;\n")
patch(p25, "loc_0012E5C4: ;\n",
      "loc_0012E5C4: ;\n    if (h2_coop_main_action(0)) { MEM8(0x556DFE) = 0; goto loc_0012E5D0; }   /* co-op experiment (hand hook) */\n",
      "h2_coop_main_action(0)")
patch(p25, "loc_0012E540: ;\n",
      "loc_0012E540: ;\n    if (h2_coop_main_action(1)) { MEM8(0x556DFF) = 0; g_ebp = ebp; g_seh_ebp = ebp; esp += 4; return; }   /* co-op experiment (hand hook) */\n",
      "h2_coop_main_action(1)")
patch(p25, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_main_action(int kind);\n", "int h2_coop_main_action(int kind);")
# 26. Co-op player activation (sub_00069AD0 = retail simulation_machine_is_ready, address in eax/ebx): a player is
#     "connected" (flag bit 0, players_update_connections) when its machine is this PC or has a simulation view with
#     +0x78 set. A lockstep client has no view of the host, so the host's player never became active or spawned on
#     the joining PC (its own player took player 0's spawn point) and the two worlds differed from the first tick.
#     In a lockstep world every machine in the session's machine table counts as ready, the same on both PCs.
p26 = find("loc_00069AD0: ;\n")
patch(p26, "loc_00069AE6: ;\n",
      "loc_00069AE6: ;\n    if (h2_coop_machine_ready(ebx)) goto loc_00069B2D;   /* co-op experiment (hand hook) */\n",
      "h2_coop_machine_ready(ebx)")
patch(p26, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_machine_ready(uint32_t address);\n", "int h2_coop_machine_ready(uint32_t address);")
#     ... each game tick (sub_0013AAC0, update at [esp], simulate flag at [esp+4]): tick, flag, game time, seed.
p24g = find("loc_0013AAED: ;\n")
patch(p24g, "loc_0013AAED: ;\n",
      "loc_0013AAED: ;\n    h2_coop_game_tick(MEM32(esp), MEM8(esp + 4), MEM32(MEM32(0x51DF54) + 8), MEM32(MEM32(0x4F3CD8)));   /* co-op experiment (hand hook) */\n",
      "h2_coop_game_tick(")
patch(p24g, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_game_tick(uint32_t tick, uint32_t flag, uint32_t time, uint32_t seed);\n", "void h2_coop_game_tick(uint32_t tick")
#     ... traces: a view's state change (sub_00089790: ecx view, [esp+4] new state, [esp+8] tick argument) with the
#     world's tick, and each synchronous update the host builds (sub_00089DD0: ebx view, ecx update).
p24b = find("loc_00089790: ;\n")
patch(p24b, "    h2_coop_count(5, \"viewsend\");   /* co-op experiment (hand hook) */\n",
      "    h2_coop_count(5, \"viewsend\");   /* co-op experiment (hand hook) */\n"
      "    h2_coop_trace(\"view state set: old, new\", MEM32(ecx + 0x2c), MEM32(esp + 4), (uint32_t)(int16_t)MEM16(ecx + 2));\n"
      "    h2_coop_trace(\"view state set: tick arg, world tick\", MEM32(esp + 8), MEM32(MEM32(0x4DC04C) + 0x1214), ecx);\n",
      "view state set: old, new")
patch(p24b, "    h2_coop_trace(\"view state set: tick arg, world tick\", MEM32(esp + 8), MEM32(MEM32(0x4DC04C) + 0x1214), ecx);\n",
      "    h2_coop_trace(\"view state set: tick arg, world tick\", MEM32(esp + 8), MEM32(MEM32(0x4DC04C) + 0x1214), ecx);\n"
      "    h2_coop_view_state(ecx, MEM32(esp + 4));\n",
      "h2_coop_view_state(ecx")
patch(p24b, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_view_state(uint32_t view, uint32_t state);\n", "void h2_coop_view_state(uint32_t view")
p24c = find("loc_00089DD0: ;\n")
patch(p24c, "    h2_coop_count(3, \"syncsend\");   /* co-op experiment (hand hook) */\n",
      "    h2_coop_count(3, \"syncsend\");   /* co-op experiment (hand hook) */\n"
      "    h2_coop_watch(1, \"sync build: view state, update word0, view+0x24\", MEM32(ebx + 0x2c), MEM32(ecx), MEM32(ebx + 0x24));\n",
      "sync build: view state")
#     ... and the missed updates: keep each one the host builds (sub_000698D0, esi) and send the missed ones first when
#     the joining PC's view is active (h2_coop_sync_build at sub_00089DD0).
patch(p24c, "    h2_coop_watch(1, \"sync build: view state, update word0, view+0x24\", MEM32(ebx + 0x2c), MEM32(ecx), MEM32(ebx + 0x24));\n",
      "    h2_coop_watch(1, \"sync build: view state, update word0, view+0x24\", MEM32(ebx + 0x2c), MEM32(ecx), MEM32(ebx + 0x24));\n"
      "    h2_coop_sync_build(ebx, ecx);\n",
      "h2_coop_sync_build(ebx, ecx)")
patch(p24c, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_sync_build(uint32_t view, uint32_t update);\n", "void h2_coop_sync_build(uint32_t view")
p24d = find("loc_000698D0: ;\n")
patch(p24d, "    h2_coop_count(1, \"sim\");   /* co-op experiment (hand hook) */\n",
      "    h2_coop_count(1, \"sim\");   /* co-op experiment (hand hook) */\n    h2_coop_sim_update(esi);\n",
      "h2_coop_sim_update(esi)")
patch(p24d, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_sim_update(uint32_t update);\n", "void h2_coop_sim_update(uint32_t update);")
patch(p24c, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret);\nvoid h2_coop_watch(int id, const char *what, uint32_t a, uint32_t b, uint32_t c);\n",
      "void h2_coop_watch(int id, const char *what, uint32_t a, uint32_t b, uint32_t c);\n")

# 27. co-op: the ai scratch buffer (ai_scratch_buffer_get, retail 0x1caae0) is handed out cleared in a lockstep
# world. The path state initializer (retail 0x271300) sets only the first 4 bytes of its 0x1c-byte location when it
# has none, and the actor then copies all of it (0x1f46f0); the rest is what the shared bit vector pools left there,
# which differs between the two PCs, so the actors' AI state split a few seconds into a level.
p27 = find("loc_001D2D90: ;\n")
patch(p27, "    eax = MEM32(eax + 0x502090);\n",
      "    eax = MEM32(eax + 0x502090);\n    h2_coop_scratch_clear(eax);   /* co-op experiment (hand hook) */\n",
      "h2_coop_scratch_clear(eax)")
patch(p27, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_scratch_clear(uint32_t address);\n",
      "void h2_coop_scratch_clear(uint32_t address);")

# 28. co-op: an ai vocalization record (retail 0x20f2d0, its only caller at 0x2154af in 1.5) picks the sound's
# permutation with the second, time-seeded random seed (+4 of the seed block), and the record's length then times
# the actor's response (+0x686), so the two PCs' actors went a tick apart and the main seed split. In a lockstep
# world the call runs on a seed of its own that both PCs start the same.
p28 = find("loc_002154CA: ;\n")
patch(p28, "    PUSH32(esp, 0x002154CAu); RECOMP_ABI_CALL(0x002175A0u, sub_002175A0); /* call 0x002175A0 */\n\nloc_002154CA: ;\n",
      "    h2_coop_voice_seed(1);   /* co-op experiment (hand hook) */\n"
      "    PUSH32(esp, 0x002154CAu); RECOMP_ABI_CALL(0x002175A0u, sub_002175A0); /* call 0x002175A0 */\n\nloc_002154CA: ;\n"
      "    h2_coop_voice_seed(0);   /* co-op experiment (hand hook) */\n",
      "h2_coop_voice_seed(1)")
patch(p28, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_coop_voice_seed(int enter);\n", "void h2_coop_voice_seed(int enter);")

# 29. co-op: the frame's tick count (sub_000694B0's answer, retail 0x680c0, read by the frame's time step at
# 0x149258) is capped in a lockstep world. After a hitch the game ran every missed tick in one frame (over 100 when a
# level starts), each queueing an update message; capped, the catch-up spreads over a few frames.
p29 = find("loc_00149258: ;\n")
patch(p29, "loc_00149258: ;\n", "loc_00149258: ;\n    eax = h2_coop_tick_cap(eax);   /* co-op experiment (hand hook) */\n", "h2_coop_tick_cap(eax)")
patch(p29, "#include <math.h>\n", "#include <math.h>\n\nuint32_t h2_coop_tick_cap(uint32_t ticks);\n", "uint32_t h2_coop_tick_cap(uint32_t ticks);")

# 30. co-op: the unreliable stream's send (sub_0009F600, retail 0x95580). The joining PC sends its action message
# (type 0x28, 384 bytes = 12 of the window's 512 fragments) once a frame; while the host stalls nothing is acked and
# the window filled in about a second, so the joining PC closed the channel (reason 12). In a lockstep world a new
# action message is skipped (ret 16) while the window is over half full.
p30 = find("loc_0009F600: ;\n")
patch(p30, "loc_0009F600: ;\n",
      "loc_0009F600: ;\n    if (h2_coop_stream_send(MEM32(esp + 4), MEM32(esp + 8), MEM32(esp + 12))) { esp += 20; return; }   /* co-op experiment (hand hook) */\n",
      "h2_coop_stream_send(")
patch(p30, "#include <math.h>\n", "#include <math.h>\n\nint h2_coop_stream_send(uint32_t header, uint32_t type, uint32_t size);\n",
      "int h2_coop_stream_send(uint32_t header")

# 31. co-op: the network page heap's size (sub_00085370 reads the network configuration's 1 MB at 0x85381 for the
# 15-connection layout). The world's queue of incoming updates takes a 16 KB block per update from that heap, so a
# second's stall on the joining PC used it up and the unreliable stream failed (channel close, reason 12). With
# co-op on the heap is the largest the page heap can index.
p31 = find("loc_00085381: ;\n")
patch(p31, "loc_00085381: ;\n    eax = MEM32(0x4DC02C);\n",
      "loc_00085381: ;\n    eax = MEM32(0x4DC02C);\n    eax = h2_coop_net_heap(eax);   /* co-op experiment (hand hook) */\n",
      "h2_coop_net_heap(eax)")
patch(p31, "#include <math.h>\n", "#include <math.h>\n\nuint32_t h2_coop_net_heap(uint32_t size);\n", "uint32_t h2_coop_net_heap(uint32_t size);")

# 32. cloth solver (sub_00119E70, retail 0x117790): when a link is still longer than 2 after a pass it resets the
# cloth and runs the pass again with no limit, so a cloth whose pinned marker vertices sit far from its object (seen
# after skipping a level intro in co-op) froze the game. Capped at 4 resets per call; h2_cloth_reset_capped logs it.
p32 = find("void sub_00119E70(void)")
patch(p32, "void sub_00119E70(void)\n{\n    uint32_t ebp = 0;\n",
      "void sub_00119E70(void)\n{\n    uint32_t ebp = 0;\n    int _cloth_resets = 0;   /* retry cap (hand hook) */\n",
      "int _cloth_resets = 0;")
patch(p32, "loc_0011A0FA: ;\n    eax = MEM32(esp + 0x30);\n",
      "loc_0011A0FA: ;\n    if (++_cloth_resets > 4) {   /* retry cap (hand hook): retail resets and retries forever */\n"
      "        if (_cloth_resets == 5) h2_cloth_reset_capped(MEM32(esp + 0x30));\n        goto loc_0011A108;\n    }\n"
      "    eax = MEM32(esp + 0x30);\n",
      "if (++_cloth_resets > 4)")
patch(p32, "#include <math.h>\n", "#include <math.h>\nvoid h2_cloth_reset_capped(uint32_t index);\n",
      "void h2_cloth_reset_capped(uint32_t index);")

# 33. co-op: impulse sound start (sub_0018CAC0, retail 0x189cd0) returns the sound's length (a script sleeps on it,
# e.g. a dialogue line on an object) but sets it to 0 when this PC's sound system could not start the sound. That is
# per-machine, so the two PCs' scripts slept differently and the seed split. In a lockstep world the length is kept.
p33 = find("void sub_0018CAC0(void)")
patch(p33, "    if (CMP_NE(_fa, _fb)) goto loc_0018CCBF; /* jne: not equal / not zero */\n\nloc_0018CCAD: ;",
      "    if (CMP_NE(_fa, _fb)) goto loc_0018CCBF; /* jne: not equal / not zero */\n"
      "    if (h2_coop_keep_line_length()) goto loc_0018CCBF;   /* co-op: keep the length when the sound did not start (hand hook) */\n"
      "\nloc_0018CCAD: ;",
      "h2_coop_keep_line_length()) goto")
patch(p33, "#include <math.h>\n", "#include <math.h>\nint h2_coop_keep_line_length(void);\n", "int h2_coop_keep_line_length(void);")

# 34. co-op debug: every script function call (sub_00211B10, retail 0x209850, at the evaluate call) goes to
# h2_coop_hs_call (function index, thread, sleep_until after it), written to coop-hs-*.bin with a desync history.
p34 = find("void sub_00211B10(void)")
patch(p34, "void sub_00211B10(void)\n{\n    uint32_t ebp = 0;\n",
      "void sub_00211B10(void)\n{\n    uint32_t ebp = 0;\n    uint32_t _hs_fn = 0;   /* co-op script trace (hand hook) */\n",
      "uint32_t _hs_fn = 0;")
patch(p34, "    g_ebp = ebp; g_seh_ebp = ebp; { uint32_t _icall_target = MEM32(edx + 4); PUSH32(esp, 0x00211C1Eu);",
      "    _hs_fn = eax;   /* co-op script trace (hand hook) */\n"
      "    g_ebp = ebp; g_seh_ebp = ebp; { uint32_t _icall_target = MEM32(edx + 4); PUSH32(esp, 0x00211C1Eu);",
      "_hs_fn = eax;")
patch(p34, "loc_00211C1E: ;\n    goto loc_00211C30;",
      "loc_00211C1E: ;\n    h2_coop_hs_call(_hs_fn, edi, MEM32(esi + 8));   /* co-op script trace (hand hook) */\n    goto loc_00211C30;",
      "h2_coop_hs_call(_hs_fn")
patch(p34, "#include <math.h>\n", "#include <math.h>\nvoid h2_coop_hs_call(uint32_t fn, uint32_t thread, uint32_t sleep_after);\n",
      "void h2_coop_hs_call(uint32_t fn")

# 35. co-op: the pause menu (sub_00193FBA, when the game options say campaign) and two other places set the game
# time's paused byte (0x51DF54 -> +1). Retail never had a networked campaign, so a PC that paused stopped ticking, the
# other waited for its input and the link dropped. In a lockstep world h2_coop_no_pause() leaves game time running.
for fn, anchor in (("void sub_00193FBA(void)", "loc_00194044: ;\n    eax = MEM32(0x51DF54);\n    MEM8(eax + 1) = 1;"),
                   ("void sub_001927BB(void)", "loc_00192839: ;\n    eax = MEM32(0x51DF54);\n    MEM8(eax + 1) = 1;"),
                   ("void sub_00238AC2(void)", "loc_00238B00: ;\n    eax = MEM32(0x51DF54);\n    MEM8(eax + 1) = 1;")):
    p35 = find(fn)
    patch(p35, anchor, anchor.replace("    MEM8(eax + 1) = 1;",
          "    if (!h2_coop_no_pause()) MEM8(eax + 1) = 1;   /* co-op: no pause in a networked campaign (hand hook) */"),
          anchor.split(":")[0] + ": ;\n    eax = MEM32(0x51DF54);\n    if (!h2_coop_no_pause())")
    patch(p35, "#include <math.h>\n", "#include <math.h>\nint h2_coop_no_pause(void);\n", "int h2_coop_no_pause(void);")

# 36. co-op: the campaign pause list's choice handler (sub_00238A67, retail handle_item 0x231fe3; items 0 resume,
# 1 revert, 2 restart, 3 settings, 4 save and quit). Revert and Restart act on one PC's world, so on the joining PC of
# a lockstep world h2_coop_menu_block(item) ignores them (the host's choice already runs on both PCs). Save and Quit
# stays available to both.
p36 = find("void sub_00238A67(void)")
patch(p36, "    edx = edx & 0xFFFF;\n",
      "    edx = edx & 0xFFFF;\n"
      "    if (h2_coop_menu_block(edx)) goto loc_00238ABF;   /* co-op: host-only pause items (hand hook) */\n",
      "h2_coop_menu_block(edx)")
patch(p36, "#include <math.h>\n", "#include <math.h>\nint h2_coop_menu_block(uint32_t item);\n", "int h2_coop_menu_block(uint32_t item);")

# 37. co-op: the effect distance gate (sub_001790A0, retail 0x176210). An effect whose definition has a distance range
# spawns only if one of this PC's local players is within it, and then only if its source cluster is visible in this
# PC's last render. Both are per-machine, and an effect marked deterministic draws from the main seed (accelerations,
# spawned objects), so at Outskirts update 23268 an effect ran on the host only and the seed split. In a lockstep world
# h2_coop_effect_gate(parameters) decides from every player's unit and ignores visibility (0/1), or returns -1.
p37 = find("void sub_001790A0(void)")
patch(p37, "loc_001790A0: ;\n    eax = MEM32(edi + 4);\n",
      "loc_001790A0: ;\n"
      "    { int _gate = h2_coop_effect_gate(edi);   /* co-op: same effect gate on both PCs (hand hook) */\n"
      "      if (_gate >= 0) { SET_LO8(eax, (uint8_t)_gate); g_ebp = ebp; g_seh_ebp = ebp; esp += 4; return; } }\n"
      "    eax = MEM32(edi + 4);\n",
      "h2_coop_effect_gate(edi)")
patch(p37, "#include <math.h>\n", "#include <math.h>\nint h2_coop_effect_gate(uint32_t parameters);\n", "int h2_coop_effect_gate(uint32_t parameters);")

# 38. co-op debug: every effect_new_from_parameters call (sub_00178E30, retail 0x175fa0) goes in the tick record
# (h2_coop_effect_trace: tag, guest caller, source position), to find effects that run on one PC only.
p38 = find("void sub_00178E30(void)")
patch(p38, "loc_00178E30: ;\n    PUSH32(esp, ecx);\n",
      "loc_00178E30: ;\n    h2_coop_effect_trace(MEM32(esp + 4), MEM32(esp));   /* co-op debug: effect log (hand hook) */\n    PUSH32(esp, ecx);\n",
      "h2_coop_effect_trace(MEM32(esp + 4)")
patch(p38, "#include <math.h>\n", "#include <math.h>\nvoid h2_coop_effect_trace(uint32_t parameters, uint32_t caller);\n",
      "void h2_coop_effect_trace(uint32_t parameters, uint32_t caller);")

# 39. co-op: unit look-at target (sub_001159D0, retail 0x1132f0), run from the node update (retail 0xbd610). A unit
# with flag +0x137 bit 0 turns two nodes (head, eyes) toward the first active LOCAL player's view position. The local
# player is per machine (host: the host's player, joined PC: its own), so the same unit got another pose on each PC.
# In a lockstep world h2_coop_look_target(unit) names the nearest player unit's centre instead (guest address, 0 for
# none), or returns 0xFFFFFFFF to leave the game's own choice.
p39 = find("void sub_001159D0(void)")
patch(p39, "loc_00115A1B: ;\n",
      "loc_00115A1B: ;\n"
      "    { uint32_t _look = h2_coop_look_target(edi);   /* co-op: same look-at target on both PCs (hand hook) */\n"
      "      if (_look != 0xFFFFFFFFu) { ebp = _look; goto loc_00115A32; } }\n",
      "h2_coop_look_target(edi)")
patch(p39, "#include <math.h>\n", "#include <math.h>\nuint32_t h2_coop_look_target(uint32_t unit);\n",
      "uint32_t h2_coop_look_target(uint32_t unit);")

# 40. co-op: a player whose PC left the game no longer counts as dead for the safe-to-save check and the all-dead revert
#     (sub_00154E70 recomputes players_globals +4 all dead / +5 one dead each tick; ecx = the player).
p40 = find("loc_00154ED2: ;\n")
patch(p40, "loc_00154ED2: ;\n",
      "loc_00154ED2: ;\n    if (h2_coop_player_gone(ecx)) goto loc_00154E90;   /* co-op: the other PC left (hand hook) */\n",
      "h2_coop_player_gone(ecx)")
patch(p40, "#include <math.h>\n", "#include <math.h>\nint h2_coop_player_gone(uint32_t player);\n",
      "int h2_coop_player_gone(uint32_t player);")

# 41. co-op debug: Havok's pool memory (vtable 0x4638B8, one object at 0x01342040, reset at each map load) hands out
#     blocks from LIFO free lists, so any allocation or free that runs on one PC only (outside the game tick) changes
#     where later physics objects land, and Havok's address-ordered work then runs in another order. Every allocate
#     (sub_00233250: size) and free (sub_00233420: pointer, size) reports to h2_coop_hk_op with the guest caller.
p41 = find("void sub_00233250(void)")
patch(p41, "loc_00233250: ;\n    PUSH32(esp, esi);\n",
      "loc_00233250: ;\n    h2_coop_hk_op(0, ecx, MEM32(esp + 4), 0, MEM32(esp), MEM32(esp + 0x14), esp);   /* co-op debug: Havok pool (hand hook) */\n    PUSH32(esp, esi);\n",
      "h2_coop_hk_op(0, ecx")
patch(p41, "loc_00233420: ;\n    eax = MEM32(esp + 8);\n",
      "loc_00233420: ;\n    h2_coop_hk_op(1, ecx, MEM32(esp + 8), MEM32(esp + 4), MEM32(esp), MEM32(esp + 0x14), esp);   /* co-op debug: Havok pool (hand hook) */\n    eax = MEM32(esp + 8);\n",
      "h2_coop_hk_op(1, ecx")
patch(p41, "#include <math.h>\n", "#include <math.h>\nvoid h2_coop_hk_op(int op, uint32_t pool, uint32_t size, uint32_t ptr, uint32_t caller, uint32_t caller2, uint32_t sp);\n",
      "void h2_coop_hk_op(int op, uint32_t pool, uint32_t size, uint32_t ptr, uint32_t caller, uint32_t caller2, uint32_t sp);")

# 42. co-op: the joining PC's extra Havok rebuild. After a checkpoint save the host marks its next update (sub_0006A680
#     sets +0x403C from +0x2E; sub_0008BC90 decodes it on the joining PC), and in the joining PC's world modes (world
#     +8 = 3 or 5) the tick's sub_00069790 then runs the four load callbacks at 0x47A8E0 (and 0x47A8F0): the whole
#     Havok world is torn down and built again. Both PCs already rebuilt it identically while saving; this second
#     rebuild runs on one PC only, inside a tick, and reshuffles that PC's Havok pool, so bodies are processed in
#     another order from then on and physics drifts apart (2026-12-05: the layouts split at every checkpoint, the
#     desyncs followed). In a lockstep world h2_coop_skip_reload drops it.
p42 = find("void sub_00069790(void)")
patch(p42, "loc_00069865: ;\n    SET_LO8(eax, MEM8(edi + 0x403C));\n",
      "loc_00069865: ;\n    if (h2_coop_skip_reload(edi)) goto loc_000698AC;   /* co-op: no one-PC Havok rebuild (hand hook) */\n    SET_LO8(eax, MEM8(edi + 0x403C));\n",
      "h2_coop_skip_reload(edi)")
patch(p42, "#include <math.h>\n", "#include <math.h>\nint h2_coop_skip_reload(uint32_t sim);\n",
      "int h2_coop_skip_reload(uint32_t sim);")

# 43. a cluster index from another structure bsp. sub_0014D0E0 (the clusters within a radius: a flood fill through
#     the cluster portals of the loaded bsp, 0x4ECC18 -> +0x9C count, +0xA0 clusters of 0xB0 bytes) trusts its start
#     cluster. During a checkpoint revert that crosses a bsp switch, sub_0011E8E0 runs the dispose callbacks while the
#     old bsp is still loaded, and objects reconnected there (sub_000D73A0 -> sub_000BA630 -> sub_001D2F10) can carry
#     a cluster of the checkpoint's bsp: past the end of the loaded one, the portal list pointer is garbage (2026-12-05
#     co-op host crash in the resync revert, guest 0x7A509A50) and the visited table 0x4F3CE8 is written out of
#     bounds. h2_cluster_out_of_range returns 0 clusters for such a start; the reconnect after the switch fills them.
p43 = find("void sub_0014D0E0(void)")
patch(p43, 'loc_0014D0E0: ;\n    PUSH32(esp, ecx);\n    edx = MEM32(0x4ECC18);\n', 'loc_0014D0E0: ;\n    if (h2_cluster_out_of_range(MEM16(esp + 4))) { eax = 0; g_ebp = ebp; g_seh_ebp = ebp; esp += 24; return; }   /* hand hook: patch 43 */\n    PUSH32(esp, ecx);\n    edx = MEM32(0x4ECC18);\n', "h2_cluster_out_of_range(MEM16(esp + 4))")
patch(p43, '#include <math.h>\n', '#include <math.h>\nint h2_cluster_out_of_range(uint32_t cluster);\n', "int h2_cluster_out_of_range(uint32_t cluster);")

# 44. co-op: weapon events of the other PC's player. sub_0010B060 (a weapon event: pickup, ready, ...) finds the local
#     user whose HUD holds the weapon (sub_00169112) and sub_000F0BE0 then, for that user's player only, writes the
#     body's weapon timers (+0x1FA / +0x1FB, read by sub_000D39D0 in the weapon update) and raises body events
#     (sub_000E8E10), and sub_0016B736 updates the HUD hints. With no local user (the other PC's player in System
#     Link), sub_0016B736 instead runs sub_0010ACF0, which gives the weapon a lock-on target (+0x250/254/258) that the
#     owner's PC never sets; the projectiles then fly differently (2026-12-05 auto36: weapon +0x250 split at update
#     25292, projectiles at 25484, desync 25587). In a lockstep world: a player's weapon gets a virtual user 0x100
#     (h2_coop_virtual_user) so both PCs run the timers and events for every player, sub_0016B736 skips its HUD part for
#     it, and sub_0010ACF0 gives no player's weapon a target (as the owner's PC, where it never runs for them).
def proto44(path, line):
    t = path.read_text(encoding="utf-8")
    if line not in t:
        path.write_text(t.replace("#include <math.h>\n", "#include <math.h>\n" + line + "\n", 1), encoding="utf-8")
p44 = find("void sub_0010B060(void)")
patch(p44, "loc_0010B068: ;\n    edi = eax;\n",
      "loc_0010B068: ;\n    edi = eax;\n    if (edi == 0xFFFFFFFFu) edi = h2_coop_virtual_user(ebx);   /* hand hook: patch 44 */\n",
      "edi = h2_coop_virtual_user(ebx)")
patch(p44, "loc_0010B06F: ;\n    eax = MEM32(0x4F54F0);\n    eax = MEM32(eax + edi * 4 + 0xC);\n",
      "loc_0010B06F: ;\n    eax = MEM32(0x4F54F0);\n    eax = h2_coop_user_player(eax, edi);   /* hand hook: patch 44 */\n",
      "loc_0010B06F: ;\n    eax = MEM32(0x4F54F0);\n    eax = h2_coop_user_player")
proto44(p44, "uint32_t h2_coop_virtual_user(uint32_t weapon);")
proto44(p44, "uint32_t h2_coop_user_player(uint32_t table, uint32_t user);")
p44 = find("void sub_000F0BE0(void)")
patch(p44, "loc_000F0BEF: ;\n    eax = MEM32(0x4F54F0);\n    eax = MEM32(eax + edi * 4 + 0xC);\n",
      "loc_000F0BEF: ;\n    eax = MEM32(0x4F54F0);\n    eax = h2_coop_user_player(eax, edi);   /* hand hook: patch 44 */\n",
      "h2_coop_user_player(eax, edi)")
proto44(p44, "uint32_t h2_coop_user_player(uint32_t table, uint32_t user);")
p44 = find("void sub_0016B736(void)")
patch(p44, "loc_0016B736: ;\n    PUSH32(esp, ebp);\n    ebp = esp;\n",
      "loc_0016B736: ;\n    if (MEM32(esp + 4) != 0xFFFFFFFFu && MEM32(esp + 4) >= 0x100u) { g_ebp = ebp; g_seh_ebp = ebp; esp += 16; return; }   /* hand hook: patch 44, no HUD for the other PC's player */\n    PUSH32(esp, ebp);\n    ebp = esp;\n",
      "no HUD for the other PC's player")
p44 = find("void sub_0010ACF0(void)")
patch(p44, "loc_0010AD7E: ;\n    edx = MEM32(0x4F54F4);\n",
      "loc_0010AD7E: ;\n    if (h2_coop_lockstep_now()) goto loc_0010AE77;   /* hand hook: patch 44, no lock-on for players' weapons */\n    edx = MEM32(0x4F54F4);\n",
      "no lock-on for players' weapons")
proto44(p44, "int h2_coop_lockstep_now(void);")

# 50. Bots in the background (src/h2_interp.c, g_h2_bots_hidden; 2026-12-07, the user: "have a user play fullscreen
#     deathmatch and the bots being integrated into the game"). When player 1 is a person and every other local player
#     is a bot (set by the dev build's bot code; never in other builds): sub_00229EF0 tells every window it sets up
#     (sub_00229A90) and its window loop (sub_0002B5B0, which keeps the count at 0x4C686C for the split-screen border
#     lines, sub_00141115, and the HUD) that there is one view, so player 1 is full screen; the bots' windows are still
#     set up (their cameras stay live for the bots) but the loop does not draw them.
p50 = find("void sub_00229EF0(void)")
patch(p50, 'loc_00229FF2: ;\n    edx = MEM32(esp + 0x10);\n    PUSH32(esp, eax);\n    PUSH32(esp, edx);\n    PUSH32(esp, ebp);\n',
      'loc_00229FF2: ;\n    edx = MEM32(esp + 0x10);\n    PUSH32(esp, eax);\n    PUSH32(esp, edx);\n    PUSH32(esp, h2_split_layout_count(edi, ebp));   /* hand hook: patch 50, a human alone on screen with bots */\n',
      "h2_split_layout_count(edi, ebp)")
patch(p50, '    PUSH32(esp, ebp);\n    eax = edx;\n    fp_pop(); /* fstp st(0) */\n',
      '    PUSH32(esp, h2_split_layout_count(0, ebp));   /* hand hook: patch 50, the border lines and HUD read this count */\n    eax = edx;\n    fp_pop(); /* fstp st(0) */\n',
      "h2_split_layout_count(0, ebp)")
patch(p50, "#include <math.h>\n", "#include <math.h>\n\nuint32_t h2_split_layout_count(uint32_t window, uint32_t count);\n", 'uint32_t h2_split_layout_count(uint32_t window, uint32_t count);')
p50 = find("void sub_0002B5B0(void)")
patch(p50, 'loc_0002B670: ;\n',
      "loc_0002B670: ;\n    if (h2_split_skip_window(esi)) goto loc_0002B6C9;   /* hand hook: patch 50, bots' views not drawn */\n",
      "h2_split_skip_window(esi)")
patch(p50, "#include <math.h>\n", "#include <math.h>\n\nint h2_split_skip_window(uint32_t window);\n", 'int h2_split_skip_window(uint32_t window);')
# 51. Dedicated System Link server (src/h2_server.c, idle unless data\server.ini enables it).
#     Its game-thread work (lobby calls, web page jobs, kicks, end game) runs once per network update,
#     right after the co-op tick in sub_0006EDF0 (patch 21b).
p51 = find("void sub_0006EDF0(void)")
patch(p51, '    h2_coop_tick("network update");   /* co-op experiment (hand hook) */\n',
      '    h2_coop_tick("network update");   /* co-op experiment (hand hook) */\n    h2_server_frame();   /* dedicated server (hand hook) */\n',
      "h2_server_frame();")
patch(p51, "#include <math.h>\n", "#include <math.h>\n\nvoid h2_server_frame(void);\n", "void h2_server_frame(void);")
#     Spectator host slot: sub_00160780 (retail 0x15DD40) decides whether player eax may spawn now (returns al).
#     The server's own player is never allowed to, so it watches without a body.
p51 = find("loc_00160780: ;\n")
patch(p51, "loc_00160780: ;\n",
      "loc_00160780: ;\n    if (h2_server_hold_spawn(eax)) { SET_LO8(eax, 0); g_ebp = ebp; g_seh_ebp = ebp; esp += 4; return; }   /* dedicated server spectator (hand hook) */\n",
      "h2_server_hold_spawn(eax)")
patch(p51, "#include <math.h>\n", "#include <math.h>\n\nint h2_server_hold_spawn(uint32_t player);\n", "int h2_server_hold_spawn(uint32_t player);")
