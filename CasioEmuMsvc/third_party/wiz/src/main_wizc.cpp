// main_wizc.cpp - wizc, the Wiz / CWiz compiler driver.
//
// Compiles Wiz (.wz) and CWiz (.cwiz) source for Casio ClassWiz calculators and
// writes a ROM image (.bin) plus an assembly listing (.asm).
#include <cstdio>
#include <string>
#include <vector>

#include "build.hpp"
#include "builtin_rom.hpp"
#include "cli.hpp"
#include "cpre.hpp"
#include "cwlink.hpp"
#include "diag.hpp"
#include "directives.hpp"
#include "patch.hpp"
#include "rop.hpp"
#include "version.hpp"
#include "wiz.hpp"

using namespace wiz;

static const char* DOC =
    "wizc - the Wiz / CWiz compiler driver.\n"
    "\n"
    "Compiles Wiz (.wz) and CWiz (.cwiz) source for Casio ClassWiz calculators and\n"
    "writes a ROM image (.bin) plus an assembly listing (.asm).\n"
    "A #rop source is compiled to RAC source and then through RAC-Compiler\n"
    "(an optional external GPL-3.0 tool, never linked): the payload goes to .bin\n"
    "and the RAC @section.launcher to .launcher.bin.  RAC is required for #rop;\n"
    "run tools/fetch_rac.sh or set RAC_COMPILER.  --emit-rsc writes the source only.\n"
    "\n"
    "A source with a #cwapp section is compiled for the fx-580VN X firmware and\n"
    "patched into the built-in 580 ROM automatically; #slot n chooses the menu slot\n"
    "(1..12, default 2).  The .bin is then a complete, runnable 256 KB ROM.\n"
    "\n"
    "A CWiz source with '#patch cwreloc1' is instead compiled at origin 0 with\n"
    "rom_seg=1 (DSRI #1 prefixes), relocated into a safe code cave discovered by\n"
    "signature/structural scanning of the base ROM, and installed in the menu slot\n"
    "given by #cwapp N / #slot N (default 2).  The .bin is a complete patched ROM;\n"
    "a .patch.json descriptor records every discovered address.  '#patch addf4table'\n"
    "adds the Vietnamese F4xx glyph tables.  Both tokens may share one #patch line\n"
    "or use separate lines.  The base ROM comes from --rom or is auto-detected\n"
    "(CY-23D for cwreloc1).  No ROM addresses are hardcoded in the compiler.\n"
    "\n"
    "    wizc [options] file...\n"
    "    wizc [options] project.cwapplink -o rom.bin\n"
    "\n"
    "Options:\n"
    "  -o FILE              write the ROM image to FILE\n"
    "  --target MODEL       target calculator: 580, 880 or cy23d (default: by source)\n"
    "  --model MODEL        alias for --target (accepts cy23d for #rop sources)\n"
    "  --cwapp              force the fx-580VN X firmware app target (implies 580)\n"
    "  --rom FILE           base firmware for #cwapp / .cwapplink (default: bundled 580)\n"
    "  --force             overwrite non-blank code blocks / patch space\n"
    "  --lang LANG          force input language: wiz | cwiz   (default: by extension)\n"
    "  -S                   stop after assembly: write the .asm listing, no .bin\n"
    "  -E, --pp             preprocess only (expand directives) and print to stdout\n"
    "  --emit-rsc           for a #rop source, write RAC source (.rsc) instead of bytes\n"
    "  --rac PATH           path to rac.py (default: $RAC_COMPILER or\n"
    "                       tools/rac-compiler/rac.py)\n"
    "  --backend rac        accepted for scripts; RAC is the only ROP backend\n"
    "  --rac-launcher       accepted for scripts; the RAC launcher is always used\n"
    "  --no-asm             do not write the .asm listing\n"
    "  --color[=WHEN]       colour diagnostics: auto | always | never  (default: auto)\n"
    "  -v, --verbose        print extra detail\n"
    "  --version            print the version and exit\n"
    "  -h, --help           show this help and exit\n"
    "\n"
    "Examples:\n"
    "  wizc hello.cwiz -o hello.bin\n"
    "  wizc --target 580 game.wz\n"
    "  wizc --target 880 --no-asm demo.cwiz\n"
    "  wizc project.cwapplink -o multi.bin\n"
    "\n"
    "Targets:\n"
    "  580   ML620906  nX-U16/100  192x63  1 bitplane\n"
    "  880   ML620909  nX-U8/100   192x64  2 bitplanes\n"
    "  cy23d ML620906  nX-U16/100  192x63  (ROP via tools/rac-compiler/cy23d)\n";

static std::string target_desc(const std::string& name) {
    if (name == "cw") return "580 ML620906 nX-U16/100";
    if (name == "cwii") return "880 ML620909 nX-U8/100";
    if (name == "cwapp") return "580 ML620906 nX-U16/100 (firmware patch)";
    return name;
}

static std::string resolve_target(const Cli& args, Diag& d, const std::string& src) {
    if (args.has("cwapp")) return "cwapp";
    if (args.has("target")) {
        auto name = canonical(args.value("target"));
        if (!name || *name == "cwapp")
            d.fatal(fmt("unknown target '%s' (use 580, 880 or cy23d)",
                        args.value("target").c_str()));
        return *name;
    }
    if (!src.empty()) {
        bool ok = false;
        std::string text = read_text_file(src, &ok);
        // #patch selects the build target before compilation: the blob must be
        // compiled at origin 0 with the relocation target's DSRI bank.
        // A #rop source is routed before CWiz preprocessing; running the
        // #patch probe on it would reject the ROP-only directives (#rop,
        // #org, #launcher) before the backend is selected.
        if (ok && !source_is_rop(text) && language_of(src, args.value("lang")) == "cwiz") {
            try {
                std::string pt = cwiz_patch_target(text, src);
                if (!pt.empty()) {
                    if (args.has("cwapp"))
                        d.fatal("#patch cannot be combined with --cwapp", src);
                    if (args.has("target")) {
                        auto requested = canonical(args.value("target"));
                        if (!requested || *requested != pt)
                            d.fatal(fmt("#patch %s needs --target %s (or no --target)",
                                        pt.c_str(), pt.c_str()), src);
                    }
                    return pt;
                }
            } catch (const CompileError& e) {
                CwizPos p = cwiz_error_pos(src, e.line);
                d.fatal(e.what(), p.file, p.line, e.col);
            } catch (const std::exception& e) {
                d.fatal(e.what(), src);
            }
        }
        std::vector<std::string> declared;
        if (ok) {
            try {
                declared = declared_targets(text);
            } catch (const SectionError& e) {
                d.fatal(e.what());
            }
        }
        // A #cwapp section means "firmware app": build it and patch the built-in
        // 580 ROM unless the user explicitly selected another calculator above.
        if (contains(declared, "cwapp")) return "cwapp";
        if (declared.size() == 1) return declared[0];
        if (!declared.empty() && !contains(declared, DEFAULT_TARGET)) return declared[0];
    }
    return "";
}

static void output_paths(const std::string& src, const std::string& out, std::string& bin_path,
                         std::string& asm_path) {
    std::string base = splitext_root(out.empty() ? src : out);
    if (!out.empty()) {
        bin_path = out;
        base = splitext_root(bin_path);
    } else {
        bin_path = base + ".bin";
    }
    asm_path = base + ".asm";
}

static bool print_preprocessed(const std::string& src, const Cli& args, Diag& d) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) d.fatal(fmt("%s: no such file", src.c_str()));

    std::string target = resolve_target(args, d, src);
    const Target& tg = get_target(target.empty() ? DEFAULT_TARGET : target);
    bool ok = false;
    std::string text = read_text_file(src, &ok);
    if (!ok) d.fatal("cannot read file: " + src);
    if (source_is_rop(text)) {
        std::fputs(text.c_str(), stdout);
        return true;
    }
    try {
        if (language_of(src, args.value("lang")) == "cwiz")
            std::fputs(select_sections(preprocess_cwiz(text, src, tg.name), tg).c_str(), stdout);
        else
            std::fputs(select_sections(text, tg).c_str(), stdout);
    } catch (const CompileError& e) {
        CwizPos p = language_of(src, args.value("lang")) == "cwiz" ? cwiz_error_pos(src, e.line)
                                                                   : CwizPos{src, e.line};
        bool rok = false;
        std::string t2 = read_text_file(p.file, &rok);
        d.error(e.what(), p.file, p.line, e.col, rok ? source_line_at(t2, p.line) : "", e.code);
        d.help(e.hint);
        return false;
    } catch (const std::exception& e) {
        d.error(e.what(), src);
        return false;
    }
    return true;
}

static std::string rop_launcher_hex(const std::vector<uint8_t>& bytes) {
    std::string out;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i) out += ' ';
        out += fmt("%02X", bytes[i]);
    }
    return out;
}

static bool compile_rop_one(const std::string& src, const Cli& args, Diag& d,
                            const std::string& text) {
    // A ROP source may name any registered RAC model via --target; those ids
    // are not canonical CWiz targets, so resolve them before the strict
    // target canonicalizer rejects them.  The family target is still used for
    // the RAM map and emitter.
    std::string target;
    if (args.has("target") && rop_model::resolve_model(args.value("target")).valid)
        target = args.value("target");
    else
        target = resolve_target(args, d, src);
    std::string model_id = target;
    if (model_id == "cw") model_id = "580";
    else if (model_id == "cwii") model_id = "880";
    const auto desc = rop_model::resolve_model(model_id);
    const std::string model = desc.valid && !desc.id.empty() ? desc.id : "580";
    const std::string fam_target = desc.family == "880" ? "cwii" : "cw";
    const std::string lang = language_of(src, args.value("lang"));
    const bool emit_rsc = args.has("emit_rsc");

    if (args.has("backend") && args.value("backend") != "rac")
        d.fatal("the direct ROP backend is retired; use --backend rac (or omit it)", src);
    if (args.has("rac_launcher"))
        d.note("--rac-launcher is always on: ROP launchers come from RAC", src);

    std::string bin_path, asm_path;
    output_paths(src, args.value("output"), bin_path, asm_path);
    std::string rsc_path = splitext_root(bin_path) + ".rsc";
    const std::string out_arg = args.value("output");
    if (emit_rsc && out_arg.size() >= 4 &&
        out_arg.compare(out_arg.size() - 4, 4, ".rsc") == 0)
        rsc_path = out_arg;
    const std::string launcher_path = splitext_root(bin_path) + ".launcher.bin";

    if (emit_rsc) {
        std::string rsc_error;
        const std::string rsc = rop_source_to_rsc(text, model, lang, rsc_error, fam_target);
        if (rsc.empty()) {
            d.error(rsc_error.empty() ? "cannot emit RAC source" : rsc_error, src);
            return false;
        }
        if (!write_text_file(rsc_path, rsc)) d.fatal("cannot write output: " + rsc_path);
        d.note(fmt("RAC source: compile with rac.py %s", desc.dir.empty() ? model.c_str() : desc.dir.c_str()),
               src);
        const bool tty = stdout_is_tty();
        std::fputs(fmt("%s %s -> %s\n", paint("RSC", style::OK, tty).c_str(),
                       bold(src, tty).c_str(), rsc_path.c_str())
                       .c_str(),
                   stdout);
        std::fputs(fmt("    [RAC source %s] run rac.py %s to produce the payload\n",
                       model.c_str(),
                       (desc.dir.empty() ? model : desc.dir).c_str())
                       .c_str(),
                   stdout);
        return true;
    }

    RacRopResult rac;
    try {
        rac = build_rop_rac(text, model, lang, rsc_path, args.value("rac"), fam_target);
    } catch (const std::exception& e) {
        d.error(e.what(), src);
        return false;
    }
    if (!rac.ok) {
        // RAC is mandatory: never write an image from a failed/absent backend.
        d.error(rac.error.empty() ? "RAC compilation failed" : rac.error, src);
        d.help("install RAC-Compiler with tools/fetch_rac.sh, or set RAC_COMPILER "
               "to its rac.py");
        return false;
    }

    const std::vector<uint8_t>& payload = rac.payload;
    const std::vector<uint8_t>& launcher = rac.launcher;
    const uint32_t payload_base = rac.payload_base;
    const uint32_t launcher_base = rac.launcher_base;
    const std::string launcher_hex = rop_launcher_hex(launcher);

    d.note(fmt("RAC compiler: %s", rac.rac_path.c_str()), src);
    d.note(fmt("RAC source: %s", rac.rsc_path.c_str()), src);
    d.note(fmt("launcher: RAC @section.launcher %zu bytes @ %04X", launcher.size(),
               launcher_base),
           src);

    std::string listing = fmt("# ROP payload @ %04X (%zu bytes)\n# launcher @ %04X (%zu bytes)\n",
                              payload_base, payload.size(), launcher_base, launcher.size());
    listing += "# launcher: " + launcher_hex + "\n";
    listing += "# built by RAC from " + rac.rsc_path + "\n";
    if (!rac.log.empty()) listing += "\n# ---- RAC ----\n" + rac.log;
    try {
        if (!args.has("no-asm") && !write_text_file(asm_path, listing))
            d.fatal("cannot write output: " + asm_path);
        if (!args.has("asm_only") && !write_binary_file(bin_path, payload))
            d.fatal("cannot write output: " + bin_path);
        if (!args.has("asm_only") && !write_binary_file(launcher_path, launcher))
            d.fatal("cannot write output: " + launcher_path);
    } catch (const std::exception& e) {
        d.fatal(fmt("cannot write output: %s", e.what()));
    }

    const bool tty = stdout_is_tty();
    const char* label = args.has("asm_only") ? "AS" : "CC";
    const std::string out_desc = args.has("asm_only") ? asm_path : bin_path;
    std::fputs(fmt("%s %s -> %s\n", paint(label, style::OK, tty).c_str(), bold(src, tty).c_str(),
                   out_desc.c_str())
                   .c_str(),
               stdout);
    std::fputs(fmt("    [ROP %s via RAC] payload %zu bytes @ %04X; launcher %zu bytes @ %04X\n",
                   model.c_str(), payload.size(), payload_base, launcher.size(), launcher_base)
                   .c_str(),
               stdout);
    if (!args.has("asm_only"))
        std::fputs(fmt("    launcher -> %s\n", launcher_path.c_str()).c_str(), stdout);
    return true;
}

// The stock ROM a cwapp/link build patches: --rom FILE or the bundled 580.
static std::vector<uint8_t> cwapp_base_rom(const Cli& args, Diag& d) {
    if (args.has("rom")) {
        bool ok = false;
        std::vector<uint8_t> rom = read_binary_file(args.value("rom"), &ok);
        if (!ok) d.fatal("cannot read ROM: " + args.value("rom"));
        return rom;
    }
    return std::vector<uint8_t>(kFx580VnRom, kFx580VnRom + kFx580VnRomSize);
}

// Base firmware for a #patch build: --rom FILE, otherwise auto-detected next
// to the toolchain (CY-23D for cwreloc1, the bundled 580 for cwreloc).  This is
// a file-location default, never a ROM address constant.
static std::vector<uint8_t> patch_base_rom(const Cli& args, Diag& d,
                                           const std::string& target) {
    if (args.has("rom")) return cwapp_base_rom(args, d);
    std::vector<std::string> cands;
    if (target == "cwreloc1") {
        cands.push_back(data_dir() + "/../CY-23D/rom.bin");
        cands.push_back(data_dir() + "/CY-23D/rom.bin");
        if (const char* root = std::getenv("WIZ_ROOT"))
            cands.push_back(std::string(root) + "/CY-23D/rom.bin");
    }
    for (const std::string& p : cands) {
        bool ok = false;
        std::vector<uint8_t> rom = read_binary_file(p, &ok);
        if (ok) return rom;
    }
    if (target == "cwreloc")
        return std::vector<uint8_t>(kFx580VnRom, kFx580VnRom + kFx580VnRomSize);
    d.fatal(fmt("cannot auto-detect a base ROM for #patch %s; pass --rom FILE", target.c_str()));
}

static bool compile_link(const std::string& src, const Cli& args, Diag& d) {
    if (args.has("target") && canonical(args.value("target")) == std::string("cwii"))
        d.fatal("a .cwapplink project builds fx-580VN X app code; the fx-880BTG has no "
                "cwapp boot/runtime target",
                src);
    std::vector<uint8_t> base = cwapp_base_rom(args, d);
    CwappLinkResult lr = build_cwapplink(src, base, args.has("force"));
    for (const std::string& warning : lr.warnings) d.warning(warning, src);
    if (!lr.ok) {
        d.error(lr.error, lr.error_file.empty() ? src : lr.error_file, lr.error_line);
        return false;
    }
    std::string bin_path, asm_path;
    output_paths(src, args.value("output"), bin_path, asm_path);
    if (!args.has("asm_only") && !write_binary_file(bin_path, lr.rom))
        d.fatal("cannot write output: " + bin_path);
    const bool tty = stdout_is_tty();
    std::fputs(fmt("%s %s -> %s\n", paint("CC", style::OK, tty).c_str(),
                   bold(src, tty).c_str(), bin_path.c_str())
                   .c_str(),
               stdout);
    std::fputs(fmt("    [cwapplink 580] %zu app(s), %zu bytes ROM\n", lr.apps.size(),
                   lr.rom.size())
                   .c_str(),
               stdout);
    for (const std::string& line : lr.summary) std::fputs((line + "\n").c_str(), stdout);
    return true;
}

static bool compile_one(const std::string& src, const Cli& args, Diag& d) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) d.fatal(fmt("%s: no such file", src.c_str()));

    if (is_cwapplink_path(src)) return compile_link(src, args, d);

    bool source_ok = false;
    const std::string source_text = read_text_file(src, &source_ok);
    if (!source_ok) d.fatal("cannot read file: " + src);
    if (source_is_rop(source_text))
        return compile_rop_one(src, args, d, source_text);
    if (args.has("emit_rsc")) {
        d.error("--emit-rsc applies to #rop sources only", src);
        return false;
    }

    std::string target = resolve_target(args, d, src);
    const bool asm_only = args.has("asm_only");

    // A `#patch <target>` source takes the shared compile+relocate path so this
    // CLI and the in-process IDE toolchain patch ROMs identically.  The target
    // is pre-selected here (before compilation) just like in resolve_target().
    std::string patch_target;
    if (language_of(src, args.value("lang")) == "cwiz")
        patch_target = cwiz_patch_target(source_text, src);

    BuildResult br;
    std::string patch_descriptor;
    std::vector<std::string> patch_notes;
    std::vector<std::string> patch_warnings;
    try {
        if (!patch_target.empty() && !asm_only) {
            std::vector<uint8_t> base = patch_base_rom(args, d, patch_target);
            br = build_patched_cwiz(source_text, src, base, patch_descriptor,
                                    patch_notes, patch_warnings);
        } else {
            PathBuild pb = build_path(src, target, args.value("lang"));
            br = pb.r;
        }
    } catch (const SectionError& e) {
        d.error(e.what(), src);
        return false;
    } catch (const CompileError& e) {
        CwizPos p = language_of(src, args.value("lang")) == "cwiz" ? cwiz_error_pos(src, e.line)
                                                                   : CwizPos{src, e.line};
        bool ok = false;
        std::string text = read_text_file(p.file, &ok);
        d.error(e.what(), p.file, p.line, e.col, ok ? source_line_at(text, p.line) : "", e.code);
        d.help(e.hint);
        return false;
    } catch (const std::exception& e) {
        d.error(e.what(), src);
        return false;
    }

    for (const auto& note : last_notes()) d.note(note, src);

    std::string bin_path, asm_path;
    output_paths(src, args.value("output"), bin_path, asm_path);
    const Target& tg = get_target(target.empty() ? DEFAULT_TARGET : target);

    // A #cwapp program is patched into the built-in fx-580VN X ROM right here,
    // so the .bin is a complete image that wizrun can load directly.
    bool patched = false;
    int patched_slot = br.slot;
    if (br.cwapp && br.cwapp_extra && !asm_only) {
        CwappLinkResult lr = build_cwapp_single(src, cwapp_base_rom(args, d), args.has("force"));
        for (const std::string& warning : lr.warnings) d.warning(warning, src);
        if (!lr.ok) {
            d.error(lr.error, lr.error_file.empty() ? src : lr.error_file, lr.error_line);
            return false;
        }
        br.rom = std::move(lr.rom);
        patched = true;
        patched_slot = lr.apps.empty() ? br.cwapp_slot : lr.apps.front().slot;
        for (const std::string& line : lr.summary) d.note(line, src);
    } else if (br.cwapp && !asm_only) {
        std::vector<uint8_t> rom = cwapp_base_rom(args, d);
        RomPatchReport pr = patch_rom_image(std::move(rom), br, br.slot, false, true);
        for (const std::string& warning : pr.warnings) {
            // The bundled dump is a known variant; do not repeat the hook note.
            if (pr.hook_forced && warning.rfind("set_mode at", 0) == 0) continue;
            d.note(warning, src);
        }
        if (!pr.ok) {
            d.error(pr.error, src, pr.error_line, pr.error_col,
                    pr.error_line > 0 ? source_line_at(read_text_file(src), pr.error_line) : "");
            return false;
        }
        br.rom = std::move(pr.rom);
        patched = true;
        patched_slot = pr.slot;
    }

    // `#patch <target>`: build_patched_cwiz() already relocated the blob into
    // the base ROM.  Only CLI-specific reporting and file output remain here.
    if (!patch_target.empty()) {
        if (asm_only) {
            d.note(fmt("#patch %s: writing the origin-0 blob only (-S); no ROM patch",
                       patch_target.c_str()), src);
        } else {
            for (const std::string& w : patch_warnings) d.warning(w, src);
            for (const std::string& line : patch_notes) d.note(line, src);
            patched = true;
            patched_slot = br.cwapp_extra ? br.cwapp_slot
                                          : (br.cwapp_replace_slot ? br.cwapp_replace_slot : br.slot);
            std::string desc = splitext_root(bin_path) + ".patch.json";
            if (!write_text_file(desc, patch_descriptor))
                d.fatal("cannot write output: " + desc);
            d.note("patch descriptor: " + desc, src);
        }
    }

    try {
        if (!args.has("no-asm") && !write_text_file(asm_path, br.full_asm))
            d.fatal("cannot write output: " + asm_path);
        if (!asm_only && !write_binary_file(bin_path, br.rom))
            d.fatal("cannot write output: " + bin_path);
    } catch (const std::exception& e) {
        d.fatal(fmt("cannot write output: %s", e.what()));
    }

    const bool tty = stdout_is_tty();
    std::string summary = target_desc(tg.name);
    if (patched) summary += fmt(" slot %d", patched_slot);
    std::string out_desc = asm_only ? asm_path : bin_path;
    const char* label = asm_only ? "AS" : "CC";
    std::fputs(fmt("%s %s -> %s\n", paint(label, style::OK, tty).c_str(), bold(src, tty).c_str(),
                   out_desc.c_str())
                   .c_str(),
               stdout);
    std::string detail =
        fmt("[%s] %d variables, %d bytes ROM", summary.c_str(), (int)br.variables.size(),
            (int)br.rom.size());
    std::fputs(fmt("    %s\n", dim(detail, tty).c_str()).c_str(), stdout);
    return true;
}

int main(int argc, char** argv) {
    g_argv0 = argv[0];
    set_data_dir(autodetect_data_dir(argv[0]));

    std::vector<CliOption> opts = {
        {"-o", "output", true},
        {"--output", "output", true},
        {"--target", "target", true},
        {"--model", "target", true},
        {"--cwapp", "cwapp"},
        {"--rom", "rom", true},
        {"--force", "force"},
        {"--lang", "lang", true, false, "", {"wiz", "cwiz"}},
        {"-S", "asm_only"},
        {"-E", "pp"},
        {"--pp", "pp"},
        {"--emit-rsc", "emit_rsc"},
        {"--backend", "backend", true, false, "rac", {"rac"}},
        {"--rac", "rac", true},
        {"--rac-launcher", "rac_launcher"},
        {"--no-asm", "no-asm"},
        {"--color", "color", true, true, "always", {"auto", "always", "never"}},
        {"-v", "verbose"},
        {"--verbose", "verbose"},
        {"-Wall", "wall"},
        {"--version", "version"},
        {"-h", "help"},
        {"--help", "help"},
    };
    Cli args;
    std::string err;
    if (!parse_cli(argc, argv, opts, args, err)) {
        std::fprintf(stderr, "wizc: error: %s\n", err.c_str());
        return 2;
    }

    if (args.has("help") || (args.positional.empty() && !args.has("version"))) {
        std::fputs(DOC, stdout);
        return 0;
    }
    if (args.has("version")) {
        std::printf("wizc %s\n", WIZ_VERSION);
        return 0;
    }

    try {
        set_color_mode_from_arg(args.value("color", "auto"));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "wizc: error: %s\n", e.what());
        return 2;
    }
    Diag d(program_name());

    if (args.has("output") && args.positional.size() > 1)
        d.fatal("cannot use -o with multiple source files");
    if (args.has("cwapp")) {
        std::string t = args.value("target");
        if (args.has("target") && t != "580" && t != "cw")
            d.warning(fmt("--cwapp implies --target 580; ignoring --target %s", t.c_str()));
    }

    bool ok = true;
    for (const auto& src : args.positional) {
        if (args.has("pp")) ok = print_preprocessed(src, args, d) && ok;
        else ok = compile_one(src, args, d) && ok;
    }

    d.summary();
    return (ok && d.errors == 0) ? 0 : 1;
}
