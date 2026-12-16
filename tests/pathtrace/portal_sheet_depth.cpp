// What host passes read where a ray portal over an opaque surface shows a
// blended sheet: the opaque depth (REMIXAPI_HOST_TARGET_VIEW_OPAQUE_DEPTH_EXT)
// of what lies behind the sheet, not the portal's own surface, and no sheet in
// front of the portal (REMIXAPI_HOST_TARGET_VIEW_TRANSMITTANCE_EXT). A sheet
// before the portal still counts.
#include "runtime/prepared.h"
#include "../runtime/host_pass_shaders.h"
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
  config("bounces", "0");
  ok(api.SetConfigVariable("rtx.native.backend", "pathtrace"));

  // A square in the plane x = 0, its front +X: a portal's opening.
  uint64_t id = 0x400;
  auto square = [&](remixapi_Float3D albedo, remixapi_Float3D emission, int portal, float opacity) {
    remixapi_MaterialInfoPortalEXT opening{};
    opening.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_PORTAL_EXT;
    opening.rayPortalIndex = uint8_t(portal);
    remixapi_MaterialInfoOpaqueEXT opaque{};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.pNext = portal >= 0 ? &opening : nullptr;
    opaque.albedoConstant = albedo;
    opaque.opacityConstant = opacity;
    if (opacity < 1) {
      opaque.blendType_hasvalue = 1;
      opaque.blendType_value = 0; // alpha
    }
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
  // Portal 0, 5 units before the camera, opens onto what portal 1 faces, 500
  // units away: a half transparent sheet 3 units on, a wall 7 units on.
  const remixapi_Float3D grey{.5f, .5f, .5f}, dark{0, 0, 0};
  const auto opening = square(grey, dark, 0, 1), partner = square(grey, dark, 1, 1);
  const auto wall = square(grey, dark, -1, 1), sheet = square(grey, dark, -1, .5f);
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
  // The read-out: an image of the runtime's, scaled, over the frame.
  remixapi_HostShaderInfoEXT shader{};
  shader.sType = REMIXAPI_STRUCT_TYPE_HOST_SHADER_INFO_EXT;
  shader.stage = REMIXAPI_HOST_SHADER_VERTEX_EXT;
  shader.code = kVertex;
  shader.codeBytes = sizeof(kVertex);
  remixapi_HostShaderHandleEXT vertexShader = 0, fragmentShader = 0;
  ok(remixapi_RegisterHostShaderEXT(&shader, &vertexShader));
  const remixapi_HostShaderBindingEXT bindings[] = {{10, REMIXAPI_HOST_BINDING_UNIFORM_BUFFER_EXT},
                                                    {13, REMIXAPI_HOST_BINDING_SAMPLER_EXT}};
  shader.stage = REMIXAPI_HOST_SHADER_FRAGMENT_EXT;
  shader.code = kFragment;
  shader.codeBytes = sizeof(kFragment);
  shader.bindings = bindings;
  shader.bindingCount = 2;
  shader.pushConstantBytes = 16;
  ok(remixapi_RegisterHostShaderEXT(&shader, &fragmentShader));
  const float quad[] = {-1, -1, 1, -1, 1, 1, -1, 1}, none[4] = {};
  const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
  const remixapi_HostPassVertexBindingEXT vertices = {quad, sizeof(quad), 8};
  const remixapi_HostPassAttributeEXT attribute = {0, 0, 103 /* VK_FORMAT_R32G32_SFLOAT */, 0};
  remixapi_HostPassStatisticsEXT stats{};
  stats.structSize = sizeof(stats);
  float constants[8] = {};
  remixapi_HostTargetHandleEXT shown = 0;
  auto submit = [&] {
    const remixapi_HostPassBufferEXT buffer = {10, constants, sizeof(constants)};
    const remixapi_HostPassSamplerEXT sampler = {13, shown, 0, 1, 1};
    remixapi_HostPassEXT pass{};
    pass.kind = REMIXAPI_HOST_PASS_DRAW_EXT;
    pass.vertexShader = vertexShader;
    pass.fragmentShader = fragmentShader;
    pass.buffers = &buffer;
    pass.bufferCount = 1;
    pass.samplers = &sampler;
    pass.samplerCount = 1;
    pass.pushConstants = none;
    pass.pushConstantBytes = 16;
    pass.vertexBindings = &vertices;
    pass.vertexBindingCount = 1;
    pass.attributes = &attribute;
    pass.attributeCount = 1;
    pass.indices = indices;
    pass.indexCount = 6;
    pass.srcColorBlend = pass.srcAlphaBlend = 1; // ONE
    pass.colorWriteMask = 0xf;
    const uint32_t flag = REMIXAPI_HOST_PASS_ALWAYS_EXT;
    remixapi_HostPassListFlagsEXT flags{};
    flags.sType = REMIXAPI_STRUCT_TYPE_HOST_PASS_LIST_FLAGS_EXT;
    flags.flags = &flag;
    flags.flagCount = 1;
    remixapi_HostPassListEXT list{};
    list.sType = REMIXAPI_STRUCT_TYPE_HOST_PASS_LIST_EXT;
    list.pNext = &flags;
    list.passes = &pass;
    list.passCount = 1;
    ok(remixapi_SubmitHostPassesEXT(&list));
  };
  bool sheetBefore = false, sheetPast = false;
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
    draw(wall, 3, {{-1, 0, 0, 507}, {0, 1, 0, 0}, {0, 0, -1, 0}});
    if (sheetPast)
      draw(sheet, 4, {{-1, 0, 0, 503}, {0, 1, 0, 0}, {0, 0, -1, 0}});
    if (sheetBefore)
      draw(sheet, 5, {{0, 0, 1, 0}, {0, 1, 0, 0}, {-1, 0, 0, 3}});
    submit();
    ok(api.Present(nullptr));
  });
  // The image's red at the centre, in its own units: `scale` of them are white.
  auto read = [&](remixapi_HostTargetHandleEXT target, float scale, const std::string &name) {
    shown = target;
    constants[5] = 1 / scale;        // weights.y
    for (int i = 0; i < 3000; ++i) { // (its pipeline compiles in the background)
      frame();
      ok(remixapi_GetHostPassStatisticsEXT(&stats));
      if (i > 30 && stats.draws == 1)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    require(stats.draws == 1, "The image was drawn");
    const auto path = (directory / (name + ".png")).string();
    std::filesystem::remove(path);
    ok(api.RequestPresentedScreenshot(path.c_str()));
    Image image;
    int channels = 0;
    stbi_uc *pixels = nullptr; // null until the file is written
    for (int i = 0; i < 1000 && !pixels; ++i) {
      frame();
      if (!(pixels = stbi_load(path.c_str(), &image.width, &image.height, &channels, 4)))
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(pixels && image.width > 64 && image.height > 64, "Missing captured image");
    image.pixels.assign(pixels, pixels + size_t(image.width) * image.height * 4);
    stbi_image_free(pixels);
    const float value = image.at(.5f, .5f)[0] / 255 * scale;
    std::printf("%s: %.2f\n", name.c_str(), value);
    std::fflush(stdout);
    return value;
  };
  for (const std::string visibility : {"raster", "ray"}) {
    config("primaryVisibility", visibility.c_str());
    for (const bool past : {false, true}) {
      sheetPast = past;
      sheetBefore = false;
      const std::string name = visibility + (past ? "-sheet-past" : "-no-sheet");
      const float depth = read(REMIXAPI_HOST_TARGET_VIEW_OPAQUE_DEPTH_EXT, 20, name + "-depth");
      // (A ray primary, without a raster G-buffer, shows the portal's own surface.)
      require(std::abs(depth - (visibility == "raster" ? 12 : 5)) < .3f,
              "The opaque depth is of what the portal shows");
      const float through = read(REMIXAPI_HOST_TARGET_VIEW_TRANSMITTANCE_EXT, 1, name + "-transmittance");
      require(through > .98f, "A sheet past the portal is not in front of it");
    }
    sheetPast = false;
    sheetBefore = true;
    require(read(REMIXAPI_HOST_TARGET_VIEW_TRANSMITTANCE_EXT, 1, visibility + "-sheet-before") < .6f,
            "A sheet before the portal is");
  }
  ok(api.Shutdown());
  std::printf("portal sheet depth test passed\n");
  return 0;
}
