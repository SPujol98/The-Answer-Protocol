#include "common/Socket.hpp"
#include "gui/ClientState.hpp"
#include "gui/NetClient.hpp"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <array>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

/** Prints GLFW errors, which otherwise fail silently. */
void report_glfw_error(int code, const char* description)
{
    std::cerr << "GLFW error " << code << ": " << description << '\n';
}

struct Options {
    std::string host = "127.0.0.1";
    std::string port = "4242";
    std::string name;
};

/** Reads --host, --port and --name, the same flags the CLI accepts. */
Options parse_options(int argc, char** argv)
{
    Options options;
    for (int index = 1; index < argc; index += 2) {
        if (index + 1 >= argc)
            throw std::runtime_error("Expected a value after " + std::string(argv[index]));
        const std::string flag = argv[index];
        if (flag == "--host")
            options.host = argv[index + 1];
        else if (flag == "--port")
            options.port = argv[index + 1];
        else if (flag == "--name")
            options.name = argv[index + 1];
        else
            throw std::runtime_error("Unknown option: " + flag);
    }
    return options;
}

/** The network connection and everything the GUI has learned from it. */
struct Session {
    explicit Session(int descriptor) : client(descriptor) {}

    /** Sends one command line and remembers it, so its reply can be matched. */
    void send(const std::string& line)
    {
        if (client.send(line))
            state.record_sent(line);
    }

    tap::gui::NetClient client;
    tap::gui::ClientState state;
};

/** Text boxes keep their contents between frames, so they live outside the loop. */
struct Inputs {
    std::array<char, 33> name{};
    std::array<char, 1025> command{};
};

/** Shows the name box and the Connect button until the server accepts a name. */
void draw_login(Session& session, Inputs& inputs)
{
    ImGui::InputText("Name", inputs.name.data(), inputs.name.size());
    ImGui::SameLine();
    if (ImGui::Button("Connect") && inputs.name[0] != '\0')
        session.send("CONNECT " + std::string(inputs.name.data()));
}

/** Shows every line exchanged with the server, following the newest one. */
void draw_log(const tap::gui::ClientState& state)
{
    const float reserved = ImGui::GetFrameHeightWithSpacing();
    ImGui::BeginChild("log", ImVec2(0, -reserved), ImGuiChildFlags_Borders);
    const bool at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY();
    for (const std::string& line : state.log())
        ImGui::TextUnformatted(line.c_str());
    if (at_bottom)
        ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
}

/** A free text box: Enter sends whatever is typed as a raw command. */
void draw_command_line(Session& session, Inputs& inputs)
{
    if (ImGui::InputText("Command", inputs.command.data(), inputs.command.size(),
                         ImGuiInputTextFlags_EnterReturnsTrue)) {
        if (inputs.command[0] != '\0')
            session.send(inputs.command.data());
        inputs.command[0] = '\0';
        ImGui::SetKeyboardFocusHere(-1);
    }
}

/** Builds the whole interface for one frame from the current state. */
void draw_frame(Session& session, Inputs& inputs)
{
    ImGui::SetNextWindowPos(ImVec2(20, 20), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(900, 600), ImGuiCond_FirstUseEver);
    ImGui::Begin("TAP");
    if (!session.state.connected())
        ImGui::TextUnformatted("Disconnected from the server.");
    else if (!session.state.authenticated())
        draw_login(session, inputs);
    else
        ImGui::TextUnformatted("Connected.");
    ImGui::Separator();
    draw_log(session.state);
    draw_command_line(session, inputs);
    ImGui::End();
}

} // namespace

int main(int argc, char** argv)
{
    Options options;
    try {
        options = parse_options(argc, argv);
    }
    catch (const std::exception& exception) {
        std::cerr << "tap-gui: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
    const int descriptor = tap::connect_tcp(options.host, options.port);
    if (descriptor < 0) {
        std::cerr << "tap-gui: could not connect to " << options.host << ':' << options.port
                  << '\n';
        return EXIT_FAILURE;
    }
    Session session(descriptor);
    Inputs inputs;
    options.name.copy(inputs.name.data(), inputs.name.size() - 1);
    if (!options.name.empty())
        session.send("CONNECT " + options.name);
    glfwSetErrorCallback(report_glfw_error);
    if (!glfwInit())
        return EXIT_FAILURE;
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    GLFWwindow* window = glfwCreateWindow(1280, 720, "TAP client", nullptr, nullptr);
    if (window == nullptr) {
        glfwTerminate();
        return EXIT_FAILURE;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        for (const tap::gui::ServerMessage& message : session.client.poll())
            session.state.apply(message);
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        draw_frame(session, inputs);

        ImGui::Render();
        int width = 0;
        int height = 0;
        glfwGetFramebufferSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);
    }
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return EXIT_SUCCESS;
}
