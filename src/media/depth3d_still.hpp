#pragma once

#include "media/depth3d.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pixelvr {

// 2D-to-3D for still pictures: the pure image work around the two ZipDepth passes (no model, no GPU), so the
// headless tests run exactly what the worker runs.
//
// A video frame gets one 512x288 pass. A picture has time, and the eye has time to find its mistakes, so it gets
//   1. a pass at the video size but in the picture's own shape: this one knows which thing is in front,
//   2. a pass at twice that size: sharper outlines, but less reliable about near and far,
//   3. both joined (large shapes from 1, detail from 2), and
//   4. outlines moved onto the colour edges of the picture.
// The numbers behind this choice are in docs/2D_TO_3D_PROTOTYPE.md ("Pictures").

struct Depth3DStillShape {
    int lowW = 0;
    int lowH = 0;
    int highW = 0;  // 0 = the picture is too small for the second pass to add anything
    int highH = 0;
};

// Model input sizes for a picture: multiples of 32, close to the video pass in pixels, in the picture's shape.
Depth3DStillShape depth3dStillShape(int width, int height);

// Area-averaged copy as three planes (R, G, B; 0..1). An empty result means a wrong buffer or size.
void depth3dStillResize(const std::vector<uint8_t>& rgba, int width, int height, int outW, int outH,
                        std::vector<float>& planar);

// Large shapes from `low`, detail from `high`; the result has the size of `high`.
bool depth3dStillFuse(const std::vector<float>& low, int lowW, int lowH, const std::vector<float>& high, int highW,
                      int highH, std::vector<float>& out);

// Raw model output -> 0 (far) .. 1 (near), with the same percentile range and near shoulder as the video path.
void depth3dStillNormalise(std::vector<float>& depth);

// Sharpens the soft ramp around an outline: every pixel in it joins the near or the far side, whichever its
// colour fits. `planar` is the picture at the size of the map. Pixels without a clear colour step stay as they are.
void depth3dStillSnapEdges(const std::vector<float>& planar, int width, int height, std::vector<float>& depth);

// False when the name says that the file holds two views (SBS, TB / OU, 3D, a stereo file type): shown as it is.
// Whole words only ("_our_trip" is not "OU"): the names of photos are arbitrary, unlike those of films.
bool depth3dFlatPictureName(const std::string& name);

// Which of a slideshow's slides the dock's 3D pill works on.
enum class Depth3DSlide { None, Still, Clip };
Depth3DSlide depth3dStillSlide(bool animated, bool sphere, const std::string& name);

// The last few maps, so that going back to a picture (or on to one prepared ahead) shows it in 3D at once.
class Depth3DStillCache {
public:
    static constexpr std::size_t kCapacity = 8;  // about 1.2 MB each
    // Null = not known. A map without pixels = this picture could not be done; it stays flat.
    std::shared_ptr<const DepthMap> find(const std::string& key);
    void put(const std::string& key, DepthMap map);
    void clear() { entries_.clear(); }
    std::size_t size() const { return entries_.size(); }

private:
    struct Entry {
        std::string key;
        std::shared_ptr<const DepthMap> map;
    };
    std::vector<Entry> entries_;  // the most recently used one last
};

} // namespace pixelvr
