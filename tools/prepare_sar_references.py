import argparse
import array
import csv
import hashlib
import json
from pathlib import Path
import shutil
import sys


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1048576), b""):
            digest.update(block)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description="Copy frozen SAR goldens; only derive lossless S11 layout; never run FFT or hardware")
    parser.add_argument("--source-root", type=Path, required=True)
    parser.add_argument("--source-index-sha256", required=True)
    arguments = parser.parse_args()
    repository = Path(__file__).resolve().parents[1]
    source = arguments.source_root.resolve()
    index_path = source / "board/sar/inputs.json"
    if sha(index_path) != arguments.source_index_sha256:
        raise ValueError("unreviewed source index")
    index = json.loads(index_path.read_text())
    accepted = json.loads((repository / "config/applications/csa/references/SOURCE_ACCEPTED_STAGE_CONTRACT.json").read_text())["accepted_stage_sha256"]
    if index["schema"] != "sar-fixed-node-inputs-v1":
        raise ValueError("unknown reference source")
    data = repository / "data"
    destination = data / "sar_reference"
    destination.mkdir(exist_ok=True)
    configuration = repository / "config/applications/csa/references"
    configuration.mkdir(parents=True, exist_ok=True)
    assets = {}
    fixed = ["S2_input", "phase1", "phase2", "phase3", "gains"]
    canonical = ["S" + str(stage) for stage in range(2, 11)]
    cpu = ["S%d_CPU_math" % stage for stage in (2, 5, 7, 10)]
    for key in fixed + canonical + cpu:
        entry = index["assets"][key]
        if key in canonical and entry["sha256"] != accepted[key.lower()]:
            raise ValueError("stage reference differs from accepted baseline contract: " + key)
        original = source / "board/sar" / entry["path"]
        if original.stat().st_size != entry["bytes"] or sha(original) != entry["sha256"]:
            raise ValueError("frozen source mismatch: " + key)
        target = (data / "sar" if key in fixed else destination) / (key + ".bin")
        if not target.exists():
            shutil.copyfile(original, target)
        if sha(target) != entry["sha256"]:
            raise ValueError("existing/local asset differs; refusing overwrite: " + str(target))
        assets[key] = {"file": target.relative_to(data).as_posix(), "bytes": entry["bytes"],
            "sha256": entry["sha256"], "origin": entry["source"],
            "profile": "independent_cpu_math_RNE_not_FPGA_bit_exact" if key in cpu else "frozen_accepted_canonical",
            "runtime_input": key in fixed + canonical,
            "role":"fixed_input" if key in fixed else "node_output_reference"}
    merged = destination / "S11_Merge.bin"
    if sys.byteorder != "little" or array.array("I").itemsize != 4:
        raise ValueError("lossless S11 derivation requires LE uint32 host")
    words = array.array("I")
    with (data / assets["S10"]["file"]).open("rb") as stream:
        words.fromfile(stream, 2048 * 3000)
    derived = hashlib.sha256()
    output = None if merged.exists() else merged.open("xb")
    try:
        for row in range(2048):
            block = words[row::2048].tobytes()
            derived.update(block)
            if output: output.write(block)
    finally:
        if output: output.close()
    if sha(merged) != derived.hexdigest(): raise ValueError("S11 lossless reference differs; refusing overwrite")
    assets["S11_Merge"] = {"file": merged.relative_to(data).as_posix(), "bytes": 24576000,
        "sha256": sha(merged), "origin": "lossless column-to-row permutation of frozen S10; no FFT calculation",
        "profile": "derived_lossless_layout", "runtime_input": False}
    graph_path = repository / "config/scheduling/chapter4/contracts/hard_sar/graph.json"
    graph = json.loads(graph_path.read_text())
    if graph["node_count"] != 31 or graph["edge_count"] != 36:
        raise ValueError("wrong SAR graph")
    dimensions = {}
    for key in assets:
        stage = int(key[1:3].split("_")[0]) if key.startswith("S") and key != "S2_input" else 0
        samples = 4096 if stage in (4, 5, 6, 7) else 3000 if stage == 11 else 2048
        if key == "phase2": samples = 4096
        dimensions[key] = (4 if key == "gains" else samples * 4)
    table = configuration / "frames.csv"
    with table.open("w", newline="") as output:
        writer = csv.writer(output, lineterminator="\n")
        writer.writerow(["asset_id", "node_id", "batch_id", "frame_index", "file", "offset", "bytes", "sha256", "profile"])
        for key, entry in assets.items():
            frame_bytes = dimensions[key]
            total_frames = entry["bytes"] // frame_bytes
            global_node = key in ("S4", "S8", "S11_Merge")
            if key.startswith("S") and key != "S2_input": stage = key.split("_CPU")[0]
            else: stage = {"S2_input":"S2", "phase1":"S3", "phase2":"S6", "phase3":"S9", "gains":"S10"}[key]
            with (data / entry["file"]).open("rb") as stream:
                for frame in range(total_frames):
                    block = stream.read(frame_bytes)
                    if len(block) != frame_bytes: raise ValueError("short reference frame")
                    batch = -1 if global_node else frame // (total_frames // 4)
                    node = (stage + "_global" if stage in ("S4","S8") else stage) if global_node else stage + "_" + str(batch)
                    writer.writerow([key,node,batch,frame,entry["file"],frame * frame_bytes,frame_bytes,
                        hashlib.sha256(block).hexdigest(),entry["profile"]])
    nodes = []
    for definition in graph["nodes"]:
        identity = definition["id"]
        stage = int(identity.split("_")[0][1:])
        global_node = stage in (4,8,11)
        batch = -1 if global_node else int(identity.split("_")[1])
        output_key = "S11_Merge" if stage == 11 else "S"+str(stage)
        input_key = "S2_input" if stage == 2 else "S"+str(stage-1)
        entry = {"node_id":identity,"batch_id":batch,"reference_input":input_key,"reference_output":output_key}
        frames = assets[output_key]["bytes"] // dimensions[output_key]
        begin = 0 if global_node else batch * (frames // 4)
        end = frames if global_node else begin + frames // 4
        offset, length = begin * dimensions[output_key], (end-begin) * dimensions[output_key]
        with (data/assets[output_key]["file"]).open("rb") as stream:
            stream.seek(offset)
            digest = hashlib.sha256(stream.read(length)).hexdigest()
        entry.update(output_frame_begin=begin,output_frame_end=end,output_offset=offset,output_bytes=length,output_sha256=digest)
        input_frames=assets[input_key]["bytes"]//dimensions[input_key]
        input_begin=0 if global_node else batch*(input_frames//4)
        input_end=input_frames if global_node else input_begin+input_frames//4
        input_offset=input_begin*dimensions[input_key]
        input_length=(input_end-input_begin)*dimensions[input_key]
        with (data/assets[input_key]["file"]).open("rb") as stream:
            stream.seek(input_offset)
            input_digest=hashlib.sha256(stream.read(input_length)).hexdigest()
        entry.update(input_frame_begin=input_begin,input_frame_end=input_end,input_offset=input_offset,
                     input_bytes=input_length,input_sha256=input_digest)
        if stage in (2,5,7,10):
            cpu_key="S%d_CPU_math"%stage
            entry["cpu_reference_output"]=cpu_key
            with (data/assets[cpu_key]["file"]).open("rb") as stream:
                stream.seek(offset)
                entry["cpu_output_sha256"]=hashlib.sha256(stream.read(length)).hexdigest()
        auxiliary={3:"phase1",6:"phase2",9:"phase3",10:"gains"}.get(stage)
        if auxiliary:
            entry["gain" if stage==10 else "coefficient"]=auxiliary
            auxiliary_offset=input_begin*dimensions[auxiliary]
            auxiliary_length=(input_end-input_begin)*dimensions[auxiliary]
            with (data/assets[auxiliary]["file"]).open("rb") as stream:
                stream.seek(auxiliary_offset)
                entry["auxiliary_slice"]={"offset":auxiliary_offset,"bytes":auxiliary_length,
                    "sha256":hashlib.sha256(stream.read(auxiliary_length)).hexdigest()}
        nodes.append(entry)
    manifest = {"schema":"sar-node-reference-v1","source_index_sha256":sha(index_path),
        "graph_sha256":sha(graph_path),"node_count":31,"edge_count":36,"assets":assets,"nodes":nodes,
        "frames_file":"frames.csv","frames_sha256":sha(table),
        "purpose":"isolated node inputs only; never replacement for current execution output/completion",
        "arithmetic_scope":"canonical fixed-point and CPU mathematical references are distinct; not mixed-chain equivalence",
        "iq_format":"complex little-endian signed int16 I,Q; coefficients Q1.15; per-column gains LE uint32",
        "gain_policy":"S3 applies Gain24 once to raw S2; S7 Gain32; S10 frozen per-column gains; no reference is pre-applied twice",
        "global_layouts":"S4 transpose+548/548 zero-pad; S8 crop548/548+transpose; S11 four S10 column batches to 2048x3000 rows",
        "preparation_script_sha256":sha(Path(__file__).resolve()),
        "cpu_reference_generator_sha256":sha(source/"sar/reference.c")}
    (configuration/"manifest.json").write_text(json.dumps(manifest,indent=2)+"\n")
    print("SAR_REFERENCE_READY",len(assets),"assets; 31 nodes; frames indexed; no hardware/FFT generation")


if __name__ == "__main__":
    main()
