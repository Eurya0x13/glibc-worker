"""Add test-only streaming JNI probes to a pristine zstd-jni 1.5.7-4 tree."""

import argparse
import shutil
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
REVISION = "8250e09d6f63a70c0a27b766661cb46ca9166cf7"
GUARD = "#if defined(DEBUG) && defined(GW_ZSTD_JNI_AUDIT)"


def once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(
            f"Expected one occurrence, got {text.count(old)}: {old!r}"
        )
    return text.replace(old, new, 1)


def function(text, name, edit):
    start = text.index(name + "\n")
    opening = text.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        if text[end] == "{":
            depth += 1
        elif text[end] == "}":
            depth -= 1
        end += 1
    return (
        text[: opening + 1]
        + edit(text[opening + 1 : end - 1])
        + text[end - 1 :]
    )


def guarded(new, original):
    return f"{GUARD}\n{new}\n#else\n{original}\n#endif"


def pin(role):
    original = f"    void *{role}_buff = (*env)->GetPrimitiveArrayCritical(env, {role}, NULL);"
    replacement = f"    void *{role}_buff = zj_pin(&trace, env, &trace.{role});"
    return original, guarded(replacement, original)


def release(role, mode):
    original = f"    (*env)->ReleasePrimitiveArrayCritical(env, {role}, {role}_buff, {mode});"
    replacement = f"    zj_unpin(&trace, env, &trace.{role}, {role}, {role}_buff, {mode});"
    return original, guarded(replacement, original)


def trace_zstd(body, call):
    old = f"    size = {call};"
    new = (
        f"{GUARD}\n    zj_before(&trace, &output, &input);\n"
        "    if (trace.invalid) {\n"
        "        zj_unpin(&trace, env, &trace.src, src, src_buff, JNI_ABORT);\n"
        "        zj_unpin(&trace, env, &trace.dst, dst, dst_buff, 0);\n"
        "        abort();\n    }\n#endif\n"
        f"    size = {call};\n"
        f"{GUARD}\n    zj_after(&trace, &output, &input, size);\n#endif"
    )
    return once(body, old, new)


def pair_stream(body, operation, decompress):
    marker = (
        "    size_t dst_pos = (size_t) (*env)->GetLongField(env, obj, dst_pos_id);"
        if decompress
        else "    size_t src_pos = (size_t) (*env)->GetLongField(env, obj, src_pos_id);"
    )
    body = once(
        body,
        marker,
        marker + f"\n{GUARD}\n"
        f'    struct zj_trace trace = zj_init(env, "{operation}", dst, src,\n'
        "                                    GW_ZSTD_JNI_GUARDED_COPY);\n#endif",
    )
    for role in ("dst", "src"):
        body = once(body, *pin(role))
    marker = "    ZSTD_inBuffer input = { src_buff, src_size, src_pos };"
    body = once(
        body,
        marker,
        marker + f"\n{GUARD}\n"
        "    output.dst = trace.dst.work;\n    input.src = trace.src.work;\n#endif",
    )
    for role, mode in (("src", "JNI_ABORT"), ("dst", "0")):
        old, new = release(role, mode)
        if role == "dst":
            old = "E2: " + old.lstrip()
            new = (
                "E2:\n"
                + new
                + f"\n{GUARD}\n    if (!src_buff) return (jint)size;\n#endif"
            )
        body = once(body, old, new)
    call = (
        "ZSTD_decompressStream((ZSTD_DCtx *)(intptr_t) stream, &output, &input)"
        if decompress
        else "ZSTD_compressStream2((ZSTD_CStream *)(intptr_t) stream, &output, &input, ZSTD_e_continue)"
    )
    return trace_zstd(body, call)


def finish_stream(body, operation, directive):
    marker = "    size_t size = -ZSTD_error_memory_allocation;"
    body = once(
        body,
        marker,
        marker + f"\n{GUARD}\n"
        f'    struct zj_trace trace = zj_init(env, "{operation}", dst, NULL,\n'
        "                                    GW_ZSTD_JNI_GUARDED_COPY);\n#endif",
    )
    body = once(body, *pin("dst"))
    marker = "        ZSTD_inBuffer input = {NULL, 0, 0};"
    body = once(
        body,
        marker,
        marker + f"\n{GUARD}\n        output.dst = trace.dst.work;\n#endif",
    )
    old = (
        "        (*env)->ReleasePrimitiveArrayCritical(env, dst, dst_buff, 0);"
    )
    new = "        zj_unpin(&trace, env, &trace.dst, dst, dst_buff, 0);"
    body = once(body, old, guarded(new, old))
    call = f"ZSTD_compressStream2((ZSTD_CStream *)(intptr_t) stream, &output, &input, {directive})"
    old = f"        size = {call};"
    new = (
        f"{GUARD}\n        zj_before(&trace, &output, &input);\n"
        "        if (trace.invalid) {\n"
        "            zj_unpin(&trace, env, &trace.dst, dst, dst_buff, 0);\n"
        "            abort();\n        }\n#endif\n"
        f"        size = {call};\n"
        f"{GUARD}\n        zj_after(&trace, &output, &input, size);\n#endif"
    )
    return once(body, old, new)


def direct_stream(body, operation, call):
    old = f"    size_t result = {call};"
    new = (
        f"{GUARD}\n"
        "    const void *zj_dst = out.dst, *zj_src = in.src;\n"
        "    uint64_t zj_call = __atomic_fetch_add(&zj_counter, 1, __ATOMIC_RELAXED);\n"
        "    size_t zj_out_pos = out.pos, zj_in_pos = in.pos;\n"
        f'    zj_direct("{operation}", "dst-pre", zj_call, dst, (uintptr_t)zj_dst, (uintptr_t)out.dst, dst_cap, out.size, zj_out_pos, out.pos);\n'
        f'    zj_direct("{operation}", "src-pre", zj_call, src, (uintptr_t)zj_src, (uintptr_t)in.src, src_cap, in.size, zj_in_pos, in.pos);\n#endif\n'
        f"    size_t result = {call};\n"
        f"{GUARD}\n"
        f'    zj_direct("{operation}", "dst", zj_call, dst, (uintptr_t)zj_dst, (uintptr_t)out.dst, dst_cap, out.size, zj_out_pos, out.pos);\n'
        f'    zj_direct("{operation}", "src", zj_call, src, (uintptr_t)zj_src, (uintptr_t)in.src, src_cap, in.size, zj_in_pos, in.pos);\n'
        f'    zj_direct("{operation}", "dst-jni", zj_call, dst, (uintptr_t)zj_dst, (uintptr_t)(*env)->GetDirectBufferAddress(env, dst), dst_cap, out.size, zj_out_pos, out.pos);\n'
        f'    zj_direct("{operation}", "src-jni", zj_call, src, (uintptr_t)zj_src, (uintptr_t)(*env)->GetDirectBufferAddress(env, src), src_cap, in.size, zj_in_pos, in.pos);\n'
        "#endif"
    )
    return once(body, old, new)


def instrument(source):
    native = source / "src/main/native"
    for name in (
        "jni_outputstream_zstd.c",
        "jni_inputstream_zstd.c",
        "jni_fast_zstd.c",
    ):
        path = native / name
        text = path.read_text()
        include = f'{GUARD}\n#include "zstd_jni_audit.h"\n#endif\n'
        text = once(
            text, "#include <stdint.h>\n", "#include <stdint.h>\n" + include
        )
        if name == "jni_outputstream_zstd.c":
            text = function(
                text,
                "Java_com_github_luben_zstd_ZstdOutputStreamNoFinalizer_compressStream",
                lambda body: pair_stream(body, "compress", False),
            )
            for method, directive in (
                ("endStream", "ZSTD_e_end"),
                ("flushStream", "ZSTD_e_flush"),
            ):
                text = function(
                    text,
                    "Java_com_github_luben_zstd_ZstdOutputStreamNoFinalizer_"
                    + method,
                    lambda body, m=method, d=directive: finish_stream(
                        body, m, d
                    ),
                )
        elif name == "jni_inputstream_zstd.c":
            text = function(
                text,
                "Java_com_github_luben_zstd_ZstdInputStreamNoFinalizer_decompressStream",
                lambda body: pair_stream(body, "decompress", True),
            )
        else:
            text = function(
                text,
                "compress_direct_buffer_stream",
                lambda body: direct_stream(
                    body,
                    "compress",
                    "ZSTD_compressStream2(cctx, &out, &in, end_op)",
                ),
            )
            text = function(
                text,
                "decompress_direct_buffer_stream",
                lambda body: direct_stream(
                    body, "decompress", "ZSTD_decompressStream(dctx, &out, &in)"
                ),
            )
        path.write_text(text)
    shutil.copyfile(HERE / "zstd_jni_audit.h", native / "zstd_jni_audit.h")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "source", type=Path, help="disposable copy of pinned zstd-jni source"
    )
    args = parser.parse_args()
    revision = subprocess.check_output(
        ["git", "-C", str(args.source), "rev-parse", "HEAD"], text=True
    ).strip()
    if revision != REVISION:
        raise SystemExit(
            f"Expected zstd-jni revision {REVISION}, got {revision}"
        )
    instrument(args.source)


if __name__ == "__main__":
    main()
