import { z } from "zod";
import { categoryTool, bp, type ToolDef } from "../types.js";

export const animationTool: ToolDef = categoryTool(
  "animation",
  "Read animation data: AnimSequence info, notifies, curves and their keys, bone tracks, skeleton info and sockets.",
  {
    get_sequence_info:   bp("AnimSequence metadata: skeleton, duration, frame/key counts, sample rate, root motion, additive type, interpolation, looping. Params: assetPath", "get_anim_sequence_info"),
    get_sequence_notifies: bp("Notify events of an animation asset: name, time, duration, class, track. Params: assetPath, maxResults? = 30, offset?", "get_sequence_notifies"),
    get_sequence_curves: bp("Float and transform curves of an AnimSequence: name, type, numKeys. Params: assetPath, maxResults? = 100, offset?", "get_sequence_curves"),
    get_curve_keys:      bp("Keys of one float curve: time, value, interpMode, plus monotonic/sign summary. Optional inclusive frame window. Params: assetPath, curveName, startFrame?, endFrame?", "get_curve_keys"),
    list_bone_tracks:    bp("Bone track names of an AnimSequence. Params: assetPath, maxResults? = 100, offset?", "list_bone_tracks"),
    get_bone_track_keys: bp("Transforms of one bone track over an inclusive frame window (startFrame = 0, endFrame = -1 to the last key): parallel positions/rotations/scales arrays. Params: assetPath, boneName, startFrame?, endFrame?", "get_bone_track_keys"),
    get_skeleton_info:   bp("Reference skeleton bones (index, name, parent) and virtual bones. Params: assetPath, maxResults? = 50, offset?", "get_skeleton_info"),
    get_skeleton_sockets: bp("Sockets of a skeleton asset or skeletal mesh: name, bone, location, rotation, scale. Params: assetPath, maxResults? = 50, offset?", "get_skeleton_sockets"),
  },
  undefined,
  {
    assetPath: z.string().optional().describe("Asset path, e.g. /Game/Path/To/Anim or a skeleton/mesh path"),
    curveName: z.string().optional().describe("Float curve name for get_curve_keys"),
    boneName: z.string().optional().describe("Bone track name for get_bone_track_keys"),
    startFrame: z.number().optional().describe("Inclusive window start frame"),
    endFrame: z.number().optional().describe("Inclusive window end frame (get_bone_track_keys: -1 = last key)"),
    maxResults: z.number().optional().describe("Page size for list responses"),
    offset: z.number().optional().describe("Page offset for list responses"),
  },
);