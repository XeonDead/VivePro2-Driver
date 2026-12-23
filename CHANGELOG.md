# Changelog

## Unreleased — Development / Debug Branch

### Lens Distortion
- Extended HTC lens distortion library integration.
- Updated the loadJsonStr function signature and arguments.
- Restored the seventh distortUV argument (-2).
- Added calibration result handling.
- Implemented recommended render target scaling based on
  the HTC lens distortion enlarge ratio.

### IPD
- Implemented dynamic hardware IPD synchronization with SteamVR.
- Added dynamic Eye-to-Head transformation updates.
- Added experimental IPD offset testing.

### Visibility Meshes
- Implemented per-eye hidden area mesh generation.
- Implemented inverse / visible area meshes.
- Implemented line loop visibility boundaries.
- Added configurable visibility mesh expansion.
- Added individual switches for all three mesh types.
- Added geometry and triangulation unit tests.
- Eliminated previously visible peripheral pixel artifacts.

### Experimental Smart Distortion
- Integrated HTC Smart Mesh point retrieval.
- Implemented mesh triangulation and interpolation.
- Added fallback to the original HTC distortion calculation.
- Added experimental Y-axis inversion control.

### Diagnostics
- Added lens calibration diagnostics.
- Added projection and distortion sample logging.
- Added visibility mesh diagnostics.
- Added Smart Mesh export and comparison tools.

### Validation
- Tested on Vive Pro 2 hardware under Arch Linux.
- Verified peripheral artifact removal in Pistol Whip
  and Hellsweeper VR.
- No perceptible field-of-view reduction observed
  during comparative testing in No Man's Sky.

### Recommended Configuration
- Hidden Area Mesh: enabled
- Visible Area Mesh: enabled
- Line Loop: enabled
- Visibility Mesh Expansion: 1.0
- Smart Distortion: disabled by default
- Experimental Y inversion: disabled by default
