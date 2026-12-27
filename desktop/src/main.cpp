#include "ui/MainWindow.hpp"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <cstdio>

namespace {

// Applies the dark color palette and rounded styling used by the desktop UI.
void applyAudioWorkstationTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding    = 6.0f;
    s.ChildRounding     = 6.0f;
    s.FrameRounding     = 4.0f;
    s.GrabRounding      = 4.0f;
    s.PopupRounding     = 5.0f;
    s.ScrollbarRounding = 6.0f;
    s.FramePadding      = ImVec2(8.0f, 5.0f);
    s.ItemSpacing       = ImVec2(8.0f, 6.0f);

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.10f, 0.11f, 0.13f, 1.00f);
    c[ImGuiCol_ChildBg]          = ImVec4(0.13f, 0.14f, 0.17f, 1.00f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.18f, 0.20f, 0.24f, 1.00f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.24f, 0.27f, 0.33f, 1.00f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.28f, 0.33f, 0.40f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.22f, 0.26f, 0.33f, 1.00f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.28f, 0.36f, 0.48f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.20f, 0.45f, 0.70f, 1.00f);
    c[ImGuiCol_Header]           = ImVec4(0.20f, 0.36f, 0.56f, 0.75f);
    c[ImGuiCol_HeaderHovered]    = ImVec4(0.25f, 0.44f, 0.68f, 0.85f);
    c[ImGuiCol_HeaderActive]     = ImVec4(0.28f, 0.50f, 0.78f, 1.00f);
    c[ImGuiCol_TableHeaderBg]    = ImVec4(0.16f, 0.18f, 0.22f, 1.00f);
}

// Logs GLFW windowing/OpenGL errors to stderr.
void glfwErrorCallback(int error, const char* description) {
    std::fprintf(stderr, "[GLFW Error %d] %s\n", error, description);
}

} // namespace

// Desktop app entry point: creates the GLFW/OpenGL window, initializes ImGui, and runs the main loop.
int main(int /*argc*/, char** /*argv*/) {
    // Initialize GLFW and register the error callback.
    glfwSetErrorCallback(glfwErrorCallback);
    if (!glfwInit()) {
        return 1;
    }

    // Select the OpenGL version and GLSL shader header for this platform.
#if defined(__APPLE__)
    const char* glslVersion = "#version 150";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#else
    const char* glslVersion = "#version 130";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
#endif

    // Create the main application window and enable vertical sync.
    GLFWwindow* window = glfwCreateWindow(1360, 840, "OST Unpacker & .vgmb Studio", nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        return 1;
    }

    glfwMakeContextCurrent(window);
    glfwSwapInterval(1); // Enable vsync

    // Set up Dear ImGui with keyboard navigation, custom dark theme, and GLFW/OpenGL backends.
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    applyAudioWorkstationTheme();

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init(glslVersion);

    // Scope MainWindow so its destructor cleans up audio/files before ImGui and GLFW shut down.
    {
        vgmb::ui::MainWindow appWindow;

        // Run the main frame loop: poll input, draw the UI, clear the screen, and swap buffers.
        while (!glfwWindowShouldClose(window)) {
            glfwPollEvents();

            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplGlfw_NewFrame();
            ImGui::NewFrame();

            appWindow.render();

            ImGui::Render();
            int displayW = 0;
            int displayH = 0;
            glfwGetFramebufferSize(window, &displayW, &displayH);
            glViewport(0, 0, displayW, displayH);
            glClearColor(0.08f, 0.09f, 0.11f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

            glfwSwapBuffers(window);
        }
    }

    // Shut down ImGui backends, destroy the window, and terminate GLFW.
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
