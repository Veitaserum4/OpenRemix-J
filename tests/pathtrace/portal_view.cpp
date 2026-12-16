// What a ray portal over an opaque surface shows the camera: the view times the
// surface's albedo, and the view alone with remixapi_MaterialInfoPortalViewEXT.
#include "runtime/prepared.h"
#include <remix/remix_native_ext.h>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <image/stb_image.h>

namespace {
  void require(bool value, const char *message) {
    if (!value) {
      std::fprintf(stderr, "FAIL: %s\n", message);
      std::exit(1);
    }
  }
  void check(remixapi_ErrorCode code, int line) {
    if (code) {
      std::fprintf(stderr, "FAIL: API call failed (code %d, line %d)\n", int(code), line);
      std::exit(1);
    }
  }
#define ok(call) check((call), __LINE__)

  struct Image {
    int width = 0, height = 0;
    std::vector<unsigned char> pixels;
    // Mean RGB around a point given as fractions of the image.
    std::array<float, 3> at(float u, float v) const {
      std::array<float, 3> sum = {};
      for (int dy = -4; dy <= 4; ++dy)
        for (int dx = -4; dx <= 4; ++dx)
          for (int c = 0; c < 3; ++c)
            sum[c] += pixels[(size_t(int(v * height) + dy) * width + int(u * width) + dx) * 4 + c] / 81.f;
      return sum;
    }
  };
  float difference(const std::array<float, 3> &a, const std::array<float, 3> &b) {
    return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])});
  }
} // namespace

int main(int argc, char **argv) {
  require(argc > 1, "Expected a capture directory");
  const auto directory = std::filesystem::absolute(argv[1]);
  std::filesystem::create_directories(directory);
  remixapi_Interface api{};
  remixapi_InitializeLibraryInfo init{};
  init.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
  init.version = REMIXAPI_VERSION_MAKE(0, 1003, 0);
  ok(remixapi_InitializeLibrary(&init, &api));
  remixapi_StartupInfo startup{};
  startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
#if !defined(_WIN32)
  startup.windowWidth = 640;
  startup.windowHeight = 480;
#endif
  ok(api.Startup(&startup));
  remixapi_BackendCapabilitiesEXT caps{};
  caps.structSize = sizeof(caps);
  ok(remixapi_GetBackendCapabilitiesEXT(&caps));
  if (!(caps.supportedBackends & 2)) {
    ok(api.Shutdown());
    return 77;
  }
  auto config = [&](const char *key, const char *value) {
    ok(api.SetConfigVariable((std::string("rtx.native.pathtrace.") + key).c_str(), value));
  };
  ok(remixapi_SetConfigDefaultEXT("rtx.native.hdr", "0"));
  ok(api.SetConfigVariable("rtx.native.vsync", "0"));
  ok(api.SetConfigVariable("rtx.native.asyncPresent", "0"));
  for (const char *key : {"autoExposure", "bloom", "sigma", "sharc"})
    config(key, "0");
  config("upscaler", "off");
  config("denoiser", "reblur-sh"); // the tint belongs to the denoised composition
  config("bounces", "0");
  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"));

  // A square in the plane x = 0, its front +X: a portal's opening.
  uint64_t id = 0x400;
  auto square = [&](remixapi_Float3D albedo, remixapi_Float3D emission, int portal, bool untinted) {
    remixapi_MaterialInfoPortalViewEXT view{};
    view.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_PORTAL_VIEW_EXT;
    view.untinted = untinted;
    remixapi_MaterialInfoPortalEXT opening{};
    opening.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_PORTAL_EXT;
    opening.pNext = &view;
    opening.rayPortalIndex = uint8_t(portal);
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.pNext = portal >= 0 ? &opening : nullptr;
    opaque.albedoConstant = albedo;
    opaque.opacityConstant = 1;
    opaque.roughnessConstant = 1;
    opaque.alphaTestType = 7;
    remixapi_MaterialInfo material{};
    material.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    material.pNext = &opaque;
    material.hash = id++;
    material.emissiveColorConstant = emission;
    material.emissiveIntensity = 1;
    remixapi_MaterialHandle surfaceMaterial{};
    ok(api.CreateMaterial(&material, &surfaceMaterial));
    remixapi_HardcodedVertex vertices[4]{};
    for (unsigned i = 0; i < 4; ++i) {
      vertices[i].position[1] = i == 0 || i == 3 ? -20.f : 20.f;
      vertices[i].position[2] = i < 2 ? -20.f : 20.f;
      vertices[i].normal[0] = 1;
      vertices[i].color = 0xffffffff;
    }
    const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
    remixapi_MeshInfoSurfaceTriangles surface{};
    surface.vertices_values = vertices;
    surface.vertices_count = 4;
    surface.indices_values = indices;
    surface.indices_count = 6;
    surface.material = surfaceMaterial;
    remixapi_MeshInfo mesh{};
    mesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    mesh.hash = id++;
    mesh.surfaces_values = &surface;
    mesh.surfaces_count = 1;
    remixapi_MeshHandle handle{};
    ok(api.CreateMeshBatched(&mesh, &handle));
    return handle;
  };
  // Portal 0 before the camera opens onto what portal 1 faces, 500 units
  // away: a glowing grey wall.
  const remixapi_Float3D green{.25f, .5f, .25f}, dark{0, 0, 0};
  const auto tinted = square(green, dark, 0, false), untinted = square(green, dark, 0, true);
  const auto partner = square(green, dark, 1, false), glow = square(dark, {.4f, .4f, .4f}, -1, false);
  auto draw = [&](remixapi_MeshHandle mesh, uint64_t identity, const float(&rows)[3][4]) {
    remixapi_InstanceIdentityEXT stable{};
    stable.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    stable.instanceId = identity;
    stable.rasterVisible = 1;
    remixapi_InstanceInfo instance{};
    instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    instance.pNext = &stable;
    instance.mesh = mesh;
    instance.doubleSided = 1;
    std::copy_n(&rows[0][0], 12, &instance.transform.matrix[0][0]);
    ok(api.DrawInstance(&instance));
  };
  remixapi_MeshHandle opening = tinted;
  auto frame = remix::test::preparedFrame([&] {
    ok(api.PumpEvents());
    remixapi_CameraInfoParameterizedEXT view{};
    view.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
    view.forward = {0, 0, 1};
    view.up = {0, 1, 0};
    view.right = {1, 0, 0};
    view.aspect = 4.f / 3;
    view.fovYInDegrees = 60;
    view.nearPlane = .05f;
    view.farPlane = 1000;
    remixapi_CameraInfo camera{};
    camera.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
    camera.pNext = &view;
    ok(api.SetupCamera(&camera));
    draw(opening, 1, {{0, 0, 1, 0}, {0, 1, 0, 0}, {-1, 0, 0, 5}}); // +X to -Z: it faces the camera
    draw(partner, 2, {{1, 0, 0, 500}, {0, 1, 0, 0}, {0, 0, 1, 0}});
    draw(glow, 3, {{-1, 0, 0, 503}, {0, 1, 0, 0}, {0, 0, -1, 0}});
    ok(api.Present(nullptr));
  });
  auto capture = [&](remixapi_MeshHandle mesh, const char *name) {
    opening = mesh;
    for (int i = 0; i < 80; ++i)
      frame();
    const auto path = (directory / (std::string(name) + ".png")).string();
    std::filesystem::remove(path);
    ok(api.RequestPresentedScreenshot(path.c_str()));
    for (int i = 0; i < 300 && !std::filesystem::exists(path); ++i)
      frame();
    for (int i = 0; i < 5; ++i)
      frame();
    Image image;
    int channels = 0;
    auto *pixels = stbi_load(path.c_str(), &image.width, &image.height, &channels, 4);
    require(pixels && image.width > 64 && image.height > 64, "Missing captured image");
    image.pixels.assign(pixels, pixels + size_t(image.width) * image.height * 4);
    stbi_image_free(pixels);
    const auto c = image.at(.5f, .5f);
    std::printf("%s: %.0f %.0f %.0f\n", name, c[0], c[1], c[2]);
    return c;
  };
  for (const char *taa : {"1", "0"}) {
    config("taa", taa);
    const auto view = capture(untinted, (std::string("untinted-taa") + taa).c_str());
    require(view[0] > 100 && std::abs(view[0] - view[1]) < 3 && std::abs(view[1] - view[2]) < 3,
            "The untinted portal shows the view as it is");
    const auto through = capture(tinted, (std::string("tinted-taa") + taa).c_str());
    require(through[1] < .85f * view[1] && through[0] < .85f * through[1] && through[2] < .85f * through[1],
            "The portal's albedo tints the view");
  }
  ok(api.Shutdown());
  std::printf("portal view test passed\n");
  return 0;
}
