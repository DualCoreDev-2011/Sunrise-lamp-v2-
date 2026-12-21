"""Convert an STL mesh into a STEP file (faceted solids, one per separate body).

    pip install cadquery trimesh numpy
    python tools/stl_to_step.py model/sunrise_lamp_model.stl model/sunrise_lamp_model.step

The STEP is built from the mesh triangles, then flat neighbouring faces are merged
back together. For the exact original geometry use the Onshape document linked in
the README.
"""
import sys
import cadquery as cq
import trimesh


def stl_to_step(stl_path, step_path):
    mesh = trimesh.load(stl_path)
    solids = []
    for part in mesh.split(only_watertight=False):
        tris = part.triangles[part.area_faces > 1e-9]
        faces = []
        for tri in tris:
            pts = [cq.Vector(*map(float, p)) for p in tri]
            faces.append(cq.Face.makeFromWires(cq.Wire.makePolygon(pts, close=True)))
        solid = cq.Solid.makeSolid(cq.Shell.makeShell(faces)).fix().clean()
        if solid.Volume() < 0:           # inside-out shell: flip it
            solid = cq.Solid(solid.wrapped.Reversed())
        solids.append(solid)
    cq.exporters.export(cq.Compound.makeCompound(solids), step_path)
    return solids


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: python stl_to_step.py input.stl output.step")
    out = stl_to_step(sys.argv[1], sys.argv[2])
    print(f"{len(out)} solid(s) written to {sys.argv[2]}")
