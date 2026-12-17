"""Split monolithic lifted.c into smaller chunks, compile in parallel, and optionally link lifted.dll."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
import subprocess
import sys
import threading


def clean_stale(out_dir):
    """Remove stale generated C/object files in out_dir before re-splitting."""
    if not os.path.isdir(out_dir):
        return
    for name in os.listdir(out_dir):
        if name in ("lifted_decls.h", "lifted_dispatch.c", "split.stamp", "objs.rsp"):
            os.remove(os.path.join(out_dir, name))
        elif name.startswith("lifted_") and (
            name.endswith(".c") or name.endswith(".o")
        ):
            os.remove(os.path.join(out_dir, name))


def split_lifted(lifted_path, out_dir, chunk_size, max_chunk_bytes):
    """Split lifted.c into decls header, function chunks, and dispatch unit."""
    os.makedirs(out_dir, exist_ok=True)
    st = os.stat(lifted_path)
    stamp_path = os.path.join(out_dir, "split.stamp")
    decls_path = os.path.join(out_dir, "lifted_decls.h")
    dispatch_path = os.path.join(out_dir, "lifted_dispatch.c")

    if os.path.isfile(stamp_path):
        try:
            with open(stamp_path, "r", encoding="utf-8") as f:
                stamp = json.load(f)
            if (
                stamp.get("size") == st.st_size
                and stamp.get("mtime_ns") == st.st_mtime_ns
                and stamp.get("chunk_size") == chunk_size
                and stamp.get("max_chunk_bytes") == max_chunk_bytes
                and os.path.isfile(decls_path)
                and os.path.isfile(dispatch_path)
                and stamp.get("chunks")
                and all(os.path.isfile(os.path.join(out_dir, c)) for c in stamp["chunks"])
            ):
                chunks = [os.path.join(out_dir, c) for c in stamp["chunks"]]
                return decls_path, chunks, dispatch_path
        except (OSError, ValueError, KeyError):
            pass

    clean_stale(out_dir)

    decls_lines = []
    chunk_files = []
    dispatch_lines = []

    seen_first_fn = False
    in_fn = False
    fn_count = 0

    cur_chunk_lines = ['#include "lifted_decls.h"\n']
    cur_chunk_fns = 0
    cur_chunk_bytes = 0
    fn_buf = []

    def flush_chunk():
        nonlocal cur_chunk_lines, cur_chunk_fns, cur_chunk_bytes
        if cur_chunk_fns == 0:
            return
        name = f"lifted_{len(chunk_files):03d}.c"
        path = os.path.join(out_dir, name)
        with open(path, "w", encoding="utf-8", newline="\n") as cf:
            cf.writelines(cur_chunk_lines)
        chunk_files.append(name)
        cur_chunk_lines = ['#include "lifted_decls.h"\n']
        cur_chunk_fns = 0
        cur_chunk_bytes = 0

    with open(lifted_path, "r", encoding="utf-8") as f:
        for line in f:
            if not in_fn:
                if line.startswith("void f_") and line.rstrip().endswith("{"):
                    seen_first_fn = True
                    in_fn = True
                    fn_buf = [line]
                elif not seen_first_fn:
                    decls_lines.append(line)
                else:
                    dispatch_lines.append(line)
            else:
                fn_buf.append(line)
                if line == "}\n" or line == "}":
                    in_fn = False
                    fn_count += 1
                    fn_bytes = sum(len(s.encode("utf-8")) for s in fn_buf)
                    if cur_chunk_fns > 0 and (
                        cur_chunk_fns >= chunk_size
                        or cur_chunk_bytes + fn_bytes > max_chunk_bytes
                    ):
                        flush_chunk()
                    cur_chunk_lines.extend(fn_buf)
                    cur_chunk_fns += 1
                    cur_chunk_bytes += fn_bytes
                    fn_buf = []

    assert not in_fn, "Unexpected EOF inside function body while splitting lifted.c"
    assert fn_count > 0, "No lifted functions found in lifted.c"
    flush_chunk()

    with open(decls_path, "w", encoding="utf-8", newline="\n") as df:
        df.writelines(decls_lines)

    with open(dispatch_path, "w", encoding="utf-8", newline="\n") as dsf:
        dsf.write('#include "lifted_decls.h"\n')
        dsf.writelines(dispatch_lines)

    stamp = {
        "size": st.st_size,
        "mtime_ns": st.st_mtime_ns,
        "chunk_size": chunk_size,
        "max_chunk_bytes": max_chunk_bytes,
        "chunks": chunk_files,
        "func_count": fn_count,
    }
    with open(stamp_path, "w", encoding="utf-8", newline="\n") as sf:
        json.dump(stamp, sf, indent=2)

    print(f"Split lifted.c into {len(chunk_files)} chunks ({fn_count} functions)", flush=True)
    return decls_path, [os.path.join(out_dir, c) for c in chunk_files], dispatch_path


def is_up_to_date(src_path, obj_path, dep_mtime_ns):
    """Return True if obj_path exists, is non-empty, and is newer than src and dep."""
    try:
        ost = os.stat(obj_path)
        if ost.st_size <= 0:
            return False
        sst = os.stat(src_path)
        return ost.st_mtime_ns >= max(sst.st_mtime_ns, dep_mtime_ns)
    except OSError:
        return False


def compile_unit(base_cmd, src_path, obj_path, stop_event):
    """Compile a single C translation unit into obj_path atomically."""
    if stop_event.is_set():
        return None
    tmp_obj = obj_path + ".tmp.o"
    if os.path.exists(tmp_obj):
        try:
            os.remove(tmp_obj)
        except OSError:
            pass
    cmd = base_cmd + ["-c", src_path, "-o", tmp_obj]
    res = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if res.returncode != 0:
        if os.path.exists(tmp_obj):
            try:
                os.remove(tmp_obj)
            except OSError:
                pass
        return (src_path, res.returncode, res.stdout, res.stderr)
    os.replace(tmp_obj, obj_path)
    return (src_path, 0, res.stdout, res.stderr)


def write_rsp(path, obj_paths):
    """Write response file with normalized forward-slash double-quoted object paths."""
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        for p in obj_paths:
            norm = os.path.abspath(p).replace("\\", "/")
            f.write(f'"{norm}"\n')


def main():
    ap = argparse.ArgumentParser(description="Split and compile lifted.c in chunks.")
    ap.add_argument("--cc", required=True, help="C compiler executable (gcc or clang)")
    ap.add_argument("--lifted", required=True, help="Path to monolithic lifted.c")
    ap.add_argument("--out-dir", required=True, help="Directory for chunks and object files")
    ap.add_argument("--include", action="append", default=[], help="Include directory")
    ap.add_argument("--extra-src", action="append", default=[], help="Extra C sources to compile")
    ap.add_argument("--implib", default="", help="Import library for DLL linking")
    ap.add_argument("--out-dll", default="", help="Output DLL path to link")
    ap.add_argument("--out-rsp", default="", help="Optional path to write object response file")
    ap.add_argument("--static", action="store_true", help="Define STW_STATIC when compiling")
    ap.add_argument("--chunk-size", type=int, default=500, help="Max functions per chunk")
    ap.add_argument("--max-chunk-bytes", type=int, default=2500000, help="Max source bytes per chunk")
    ap.add_argument("--jobs", type=int, default=0, help="Parallel compile jobs (0 = auto)")
    args = ap.parse_args()

    decls_path, chunk_paths, dispatch_path = split_lifted(
        args.lifted, args.out_dir, args.chunk_size, args.max_chunk_bytes
    )
    decls_mtime_ns = os.stat(decls_path).st_mtime_ns

    tasks = []
    all_objs = []

    for cpath in chunk_paths:
        stem = os.path.splitext(os.path.basename(cpath))[0]
        opath = os.path.join(args.out_dir, f"{stem}.o")
        all_objs.append(opath)
        tasks.append((cpath, opath, decls_mtime_ns))

    dispatch_obj = os.path.join(args.out_dir, "lifted_dispatch.o")
    all_objs.append(dispatch_obj)
    tasks.append((dispatch_path, dispatch_obj, decls_mtime_ns))

    for idx, extra in enumerate(args.extra_src):
        stem = os.path.splitext(os.path.basename(extra))[0]
        opath = os.path.join(args.out_dir, f"extra_{idx:02d}_{stem}.o")
        all_objs.append(opath)
        tasks.append((extra, opath, 0))

    base_cmd = [args.cc, "-w", "-ffp-contract=off", "-O1", "-foptimize-sibling-calls"]
    if args.static:
        base_cmd.append("-DSTW_STATIC")
    for inc in args.include:
        base_cmd.extend(["-I", inc])
    base_cmd.extend(["-I", args.out_dir])

    to_compile = []
    cached = 0
    for src_path, obj_path, dep_mtime in tasks:
        if is_up_to_date(src_path, obj_path, dep_mtime):
            cached += 1
        else:
            to_compile.append((src_path, obj_path))

    total = len(tasks)
    done = cached
    if cached > 0:
        print(f"[{done}/{total}] Reusing {cached} cached object files", flush=True)

    if to_compile:
        jobs = args.jobs if args.jobs > 0 else min(4, max(1, os.cpu_count() or 2))
        stop_event = threading.Event()
        failed = None
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            futs = {
                pool.submit(compile_unit, base_cmd, src, obj, stop_event): src
                for src, obj in to_compile
            }
            for fut in as_completed(futs):
                res = fut.result()
                if res is None:
                    continue
                src, rc, out, err = res
                if rc != 0:
                    stop_event.set()
                    for pending in futs:
                        pending.cancel()
                    failed = (src, rc, out, err)
                    break
                done += 1
                print(f"[{done}/{total}] Compiled {os.path.basename(src)}", flush=True)

        if failed is not None:
            src, rc, out, err = failed
            print(f"Compilation failed ({rc}) for {src}:", file=sys.stderr, flush=True)
            if out:
                print(out, file=sys.stderr, flush=True)
            if err:
                print(err, file=sys.stderr, flush=True)
            sys.exit(rc)

    rsp_path = os.path.join(args.out_dir, "objs.rsp")
    write_rsp(rsp_path, all_objs)
    if args.out_rsp and os.path.abspath(args.out_rsp) != os.path.abspath(rsp_path):
        write_rsp(args.out_rsp, all_objs)

    if args.out_dll:
        out_dir_dll = os.path.dirname(os.path.abspath(args.out_dll))
        if out_dir_dll:
            os.makedirs(out_dir_dll, exist_ok=True)
        print(f"Linking lifted.dll ({len(all_objs)} object files)...", flush=True)
        link_cmd = [args.cc, "-shared", "-o", args.out_dll, f"@{rsp_path}"]
        if args.implib:
            link_cmd.append(args.implib)
        cc_name = os.path.basename(args.cc).lower()
        if "clang" not in cc_name:
            link_cmd.append("-Wl,--no-keep-memory")
        res = subprocess.run(link_cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if res.returncode != 0:
            print(f"Linking failed ({res.returncode}):", file=sys.stderr, flush=True)
            if res.stdout:
                print(res.stdout, file=sys.stderr, flush=True)
            if res.stderr:
                print(res.stderr, file=sys.stderr, flush=True)
            sys.exit(res.returncode)
        print(f"Built {args.out_dll}", flush=True)


if __name__ == "__main__":
    main()
