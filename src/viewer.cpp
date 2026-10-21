/*
    viewer.cpp: Contains the graphical user interface of Instant Meshes

    This file is part of the implementation of

        Instant Field-Aligned Meshes
        Wenzel Jakob, Daniele Panozzo, Marco Tarini, and Olga Sorkine-Hornung
        In ACM Transactions on Graphics (Proc. SIGGRAPH Asia 2015)

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <half.hpp>
#include "viewer.h"
#include "dedge.h"
#include "meshio.h"
#include "usdscene.h"
#include "normal.h"
#include "extract.h"
#include "subdivide.h"
#include "reorder.h"
#include "smoothcurve.h"
#include "gui_serializer.h"
#include "version.h"
#include "association.h"
#include "border.h"
#include <nanogui/theme.h>
#include <resources.h>
#include <pcg32.h>
#include <algorithm>
#define NANOVG_GL3
#include <nanovg_gl.h>
#include <fstream>
#include <tuple>
#include <unordered_map>
#include <memory>
#if defined(_WIN32)
#  include <direct.h>
#endif

#if !defined(_WIN32)
#  include <unistd.h>
#  include <sys/wait.h>
#endif

/* Matt Dark palette for flow lines, strokes and singularities */
static const uint8_t FLOW_PALETTE[7][3] = {
    { 0x22, 0xD3, 0xEE }, { 0xA7, 0x8B, 0xFA }, { 0x4A, 0xDE, 0x80 }, { 0xF4, 0x72, 0xB6 },
    { 0xFA, 0xCC, 0x15 }, { 0x60, 0xA5, 0xFA }, { 0xE5, 0xE5, 0xE5 }
};

static inline Vector3f hex_color(uint32_t rgb) {
    return Vector3f(((rgb >> 16) & 0xFF) / 255.f, ((rgb >> 8) & 0xFF) / 255.f, (rgb & 0xFF) / 255.f);
}

/* Color of a flow line: mono, by direction family (the field direction the
   line was traced along) or one palette color per line */
static Vector4u8 flow_line_color(int mode, uint32_t line, uint32_t rotation, int rosy) {
    static const uint8_t mono[3] = { 0xD4, 0xD4, 0xD4 };
    const uint8_t *c;
    if (mode == 1)
        c = mono;
    else if (mode == 3)
        c = FLOW_PALETTE[line % 7];
    else
        c = FLOW_PALETTE[rosy == 6 ? rotation % 3 : (rosy == 4 ? rotation % 2 : 0)];
    Vector4u8 value;
    value << c[0], c[1], c[2], (uint8_t) 0x0;
    return value;
}

static std::string group_thousands(uint64_t n) {
    std::string s = std::to_string(n);
    for (int i = (int) s.size() - 3; i > 0; i -= 3)
        s.insert((size_t) i, ",");
    return s;
}

/* Target slider: linear, the full width is 100% of the input polygons
   (higher targets are typed; the handle then stays at the right end) */
static Float slider_from_percent(Float percent) {
    return std::min((Float) 1, std::max((Float) 0, percent / 100));
}

static Float percent_from_slider(Float value) {
    return std::max(value * 100, (Float) 0.1);
}

static std::string base_name(const std::string &path);

static nanogui::Label *section(nanogui::Widget *parent, const std::string &caption) {
    nanogui::Label *label = new nanogui::Label(parent, caption, "sans-bold");
    label->setColor(nanogui::Color(251, 146, 60, 255));
    return label;
}

Viewer::Viewer(bool fullscreen, bool deterministic)
    : Screen(Vector2i(1280, 960), INSTANT_MESHES_TITLE, true, fullscreen),
      mOptimizer(mRes, true), mBVH(nullptr) {
    resizeEvent(mSize);
    applyMattDarkTheme();
    setBackground(Color(43, 43, 43, 255));
    mCreaseAngle = -1;
    mDeterministic = deterministic;

    mBaseColor = Vector3f(0.42f, 0.42f, 0.42f);   /* Matt Dark clay #6B6B6B */
    mEdgeFactor0 = mEdgeFactor1 = mEdgeFactor2 = Vector3f::Constant(1.0f);
    mEdgeFactor0[0] = mEdgeFactor1[2] = 0.5f;
    mInteriorFactor = Vector3f::Constant(0.5f);
    mSpecularColor = Vector3f::Constant(1.0f);

    /* Some drivers don't support packed half precision storage for 3D vectors
       (e.g. AMD..) -- be extra careful */
    mUseHalfFloats = false;
    if (strstr((const char *) glGetString(GL_VENDOR), "NVIDIA") != nullptr)
        mUseHalfFloats = true;

    Timer<> timer;
    cout << "Compiling shaders .. ";
    cout.flush();

    /* Initialize shaders for rendering geometry and fields */
    mMeshShader63.define("ROSY", "6");
    mMeshShader63.define("POSY", "3");
    mMeshShader63.init("mesh_shader_63",
        (const char *)shader_mesh_vert,
        (const char *)shader_mesh_frag,
        (const char *)shader_mesh_geo);

    mMeshShader24.define("ROSY", "2");
    mMeshShader24.define("POSY", "4");
    mMeshShader24.init("mesh_shader_24",
        (const char *)shader_mesh_vert,
        (const char *)shader_mesh_frag,
        (const char *)shader_mesh_geo);

    mMeshShader44.define("ROSY", "4");
    mMeshShader44.define("POSY", "4");
    mMeshShader44.init("mesh_shader_44",
        (const char *)shader_mesh_vert,
        (const char *)shader_mesh_frag,
        (const char *)shader_mesh_geo);

    mPointShader63.define("ROSY", "6");
    mPointShader63.define("POSY", "3");
    mPointShader63.define("POINT_MODE", "1");
    mPointShader63.init("point_shader_63",
        (const char *)shader_point_vert,
        (const char *)shader_mesh_frag,
        (const char *)shader_point_geo);

    mPointShader24.define("ROSY", "2");
    mPointShader24.define("POSY", "4");
    mPointShader24.define("POINT_MODE", "1");
    mPointShader24.init("point_shader_24",
        (const char *)shader_point_vert,
        (const char *)shader_mesh_frag,
        (const char *)shader_point_geo);

    mPointShader44.define("ROSY", "4");
    mPointShader44.define("POSY", "4");
    mPointShader44.define("POINT_MODE", "1");
    mPointShader44.init("point_shader_44",
        (const char *)shader_point_vert,
        (const char *)shader_mesh_frag,
        (const char *)shader_point_geo);

    mOrientationFieldShader.init("orientation_field_shader",
        (const char *)shader_orientation_field_vert,
        (const char *)shader_orientation_field_frag,
        (const char *)shader_orientation_field_geo);

    mPositionFieldShader.init("position_field_shader",
        (const char *)shader_position_field_vert,
        (const char *)shader_position_field_frag);

    mPositionSingularityShader.init("position_singularity_shader",
        (const char *)shader_singularity_vert,
        (const char *)shader_singularity_frag,
        (const char *)shader_singularity_geo);

    mOrientationSingularityShader.init("orientation_singularity_shader",
        (const char *)shader_singularity_vert,
        (const char *)shader_singularity_frag,
        (const char *)shader_singularity_geo);

    mFlowLineShader.init("flowline_shader",
        (const char *)shader_flowline_vert,
        (const char *)shader_flowline_frag);

    mStrokeShader.init("stroke_shader",
        (const char *)shader_flowline_vert,
        (const char *)shader_flowline_frag);

    mHighlightShader.init("highlight_shader",
        (const char *)shader_flowline_vert,
        (const char *)shader_flowline_frag);

    mOutputMeshShader.init("output_mesh_shader",
        (const char *)shader_quadmesh_vert,
        (const char *)shader_quadmesh_frag);

    mInputUVShader.init("input_uv_shader",
        (const char *)shader_quadmesh_vert,
        (const char *)shader_quadmesh_frag);

    mOutputMeshWireframeShader.init("output_mesh_wireframe_shader",
        (const char *)shader_lines_vert,
        (const char *)shader_lines_frag);

    cout << "done. (took " << timeString(timer.value()) << ")" << endl;

    auto ctx = nvgContext();

    /* Initialize user interface */
    Window *window = new Window(this, "Instant Meshes");
    window->setPosition(Vector2i(15, MenuBar::Height + 10));
    mWindow = window;
    window->setLayout(new GroupLayout());
    window->setId("viewer");

    mProgressWindow = new Window(this, "Please wait");
    mProgressLabel = new Label(mProgressWindow, " ");
    mProgressWindow->setLayout(new BoxLayout(Orientation::Vertical, Alignment::Minimum, 15, 15));
    mProgressBar = new ProgressBar(mProgressWindow);
    mProgressBar->setFixedWidth(250);
    mProgressWindow->setVisible(false);

    Button *openBtn = new Button(window, "Open...", ENTYPO_ICON_FOLDER);
    openBtn->setBackgroundColor(Color(251, 146, 60, 60));
    openBtn->setTooltip("A scene (.abc, .obj, .usd), a project (.imd), a mesh or a point cloud (Ctrl+O)");
    openBtn->setCallback([&] { openFile(""); });

    PopupButton *advancedBtn = new PopupButton(window, "Advanced");
    advancedBtn->setIcon(ENTYPO_ICON_ROCKET);
    Popup *advancedPopup = advancedBtn->popup();
    advancedPopup->setAnchorHeight(61);

    advancedPopup->setLayout(new GroupLayout());
    new Label(advancedPopup, "Current state", "sans-bold");
    Widget *statePanel = new Widget(advancedPopup);
    statePanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 5));

    Button *resetBtn = new Button(statePanel, "Reset", ENTYPO_ICON_SQUARED_CROSS);
    resetBtn->setCallback([&] { resetState(); });

    Button *loadStateBtn = new Button(statePanel, "Load", ENTYPO_ICON_UPLOAD);
    loadStateBtn->setCallback([&] { loadState(""); });

    Button *saveStateBtn = new Button(statePanel, "Save", ENTYPO_ICON_DOWNLOAD);
    saveStateBtn->setCallback([&] { saveState(""); });

    new Label(advancedPopup, "Visualize", "sans-bold");
    mVisualizeBox = new ComboBox(advancedPopup,
        { "Disabled", "Parameterization", "Hierarchy", "Creases",  "Boundaries", "Non-manifold vertices" });

    mVisualizeBox->setIcon(ENTYPO_ICON_AREA_GRAPH);
    mVisualizeBox->setCallback([&](int index){ refreshColors(); });
    mVisualizeBox->setId("visualizeBox");

    new Label(advancedPopup, "Hierarchy level", "sans-bold");
    Widget *hierarchyPanel = new Widget(advancedPopup);
    hierarchyPanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Minimum, 0, 10));

    mHierarchyMinusButton = new Button(hierarchyPanel, "", ENTYPO_ICON_MINUS);
    mHierarchyMinusButton->setCallback([&]() { setLevel(std::max(-1, mSelectedLevel - 1)); });
    mHierarchyMinusButton->setId("hierarchyMinusButton");

    mHierarchyLevelBox = new TextBox(hierarchyPanel);
    mHierarchyLevelBox->setFixedSize(Vector2i(145, 29));
    mHierarchyLevelBox->setId("hierarchyLevelBox");
    mHierarchyPlusButton = new Button(hierarchyPanel, "", ENTYPO_ICON_PLUS);
    mHierarchyPlusButton->setCallback([&]() { setLevel(std::min(mRes.levels() - 1, mSelectedLevel + 1)); });
    mHierarchyPlusButton->setId("hierarchyPlusButton");

    new Label(advancedPopup, "Crease angle", "sans-bold");

    Widget *creasePanel = new Widget(advancedPopup);
    creasePanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 20));
    mCreaseAngleSlider = new Slider(creasePanel);
    mCreaseAngleSlider->setFixedWidth(160);
    mCreaseAngleSlider->setId("creaseAngleSlider");
    mCreaseAngleBox = new TextBox(creasePanel);
    mCreaseAngleBox->setFixedSize(Vector2i(50, 25));
    mCreaseAngleBox->setId("creaseAngleBox");
    mCreaseAngleSlider->setCallback([&](Float value) {
        mCreaseAngleBox->setValue(std::to_string((int) (value * 90)));
    });
    mCreaseAngleSlider->setFinalCallback([&](Float value) {
        setCreaseAnglePrompt(true, value*90);
    });

    auto layerCB = [&] (bool) {
        repaint();
        mOrientationFieldSizeSlider->setEnabled(mLayers[OrientationField]->checked());
        mOrientationFieldSingSizeSlider->setEnabled(mLayers[OrientationFieldSingularities]->checked());
        mPositionFieldSingSizeSlider->setEnabled(mLayers[PositionFieldSingularities]->checked());
        mFlowLineSlider->setEnabled(mLayers[FlowLines]->checked());
    };
    new Label(advancedPopup, "Render layers", "sans-bold");

    mLayers[InputMesh] = new CheckBox(advancedPopup, "Input mesh", layerCB);
    mLayers[InputMeshWireframe] = new CheckBox(advancedPopup, "Input mesh wireframe", layerCB);
    mLayers[FaceLabels] = new CheckBox(advancedPopup, "Face IDs", layerCB);
    mLayers[VertexLabels] = new CheckBox(advancedPopup, "Vertex IDs", layerCB);

    Widget *flowLinePanel = new Widget(advancedPopup);
    flowLinePanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 22));

    mLayers[FlowLines] = new CheckBox(flowLinePanel, "Orientation field (flow lines)", layerCB);

    mFlowLineSlider = new Slider(flowLinePanel);
    mFlowLineSlider->setFixedWidth(30);
    mFlowLineSlider->setId("flowLineSlider");
    mFlowLineSlider->setTooltip("Controls the number of flow lines");
    mFlowLineSlider->setFinalCallback([&](Float value) { traceFlowLines(); });

    Widget *orientFieldPanel = new Widget(advancedPopup);
    orientFieldPanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 34));

    mLayers[OrientationField] = new CheckBox(orientFieldPanel, "Orientation field (n-RoSy)", layerCB);

    mOrientationFieldSizeSlider = new Slider(orientFieldPanel);
    mOrientationFieldSizeSlider->setFixedWidth(30);
    mOrientationFieldSizeSlider->setId("orientFieldSize");
    mOrientationFieldSizeSlider->setTooltip("Controls the scale of the orientation field visualization");
    mOrientationFieldSizeSlider->setCallback([&](Float value) { repaint(); });

    Widget *orientFieldSingPanel = new Widget(advancedPopup);
    orientFieldSingPanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 15));
    mLayers[OrientationFieldSingularities] = new CheckBox(orientFieldSingPanel, "Orientation field singularities", layerCB);

    mOrientationFieldSingSizeSlider = new Slider(orientFieldSingPanel);
    mOrientationFieldSingSizeSlider->setFixedWidth(30);
    mOrientationFieldSingSizeSlider->setId("orientFieldSingSize");
    mOrientationFieldSingSizeSlider->setTooltip("Controls the scale of the orientation field singularity visualization");
    mOrientationFieldSingSizeSlider->setCallback([&](Float value) { repaint(); });

    mLayers[PositionField] = new CheckBox(advancedPopup, "Position field", layerCB);

    Widget *posFieldSingPanel = new Widget(advancedPopup);
    posFieldSingPanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 30));
    mLayers[PositionFieldSingularities] = new CheckBox(posFieldSingPanel, "Position field singularities", layerCB);
    mPositionFieldSingSizeSlider = new Slider(posFieldSingPanel);
    mPositionFieldSingSizeSlider->setFixedWidth(30);
    mPositionFieldSingSizeSlider->setId("posFieldSingSize");
    mPositionFieldSingSizeSlider->setTooltip("Controls the scale of the position field singularity visualization");
    mPositionFieldSingSizeSlider->setCallback([&](Float value) { repaint(); });

    mLayers[BrushStrokes] = new CheckBox(advancedPopup, "Brush strokes", layerCB);

    mLayers[OutputMesh] = new CheckBox(advancedPopup, "Output mesh", layerCB);
    mLayers[OutputMeshWireframe] = new CheckBox(advancedPopup, "Output mesh wireframe", layerCB);
    for (int i=0; i<LayerCount; ++i)
        mLayers[i]->setId("layer_" + std::to_string(i));

    /* UV checker: a texture on the UVs of the input (when it has some) and
       of the output (those of Export mesh > UVs), to compare them */
    new Label(advancedPopup, "UV checker", "sans-bold");
    mInputUVBox = new CheckBox(advancedPopup, "On the input mesh (its UVs)", [&](bool) {
        mInputUVStale = true;
        repaint();
    });
    mOutputUVBox = new CheckBox(advancedPopup, "On the output mesh", [&](bool checked) {
        if (checked && mF_extracted.size() > 0)
            uploadOutputMesh();   /* its UVs computed if needed */
        repaint();
    });
    mOutputUVBox->setTooltip("The UVs of Export mesh > UVs (transfer or unwrap; None picks transfer when "
                             "the input has UVs, else unwrap)");
    Widget *tilingPanel = new Widget(advancedPopup);
    tilingPanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    new Label(tilingPanel, "Tiling");
    const int tilings[5] = { 1, 2, 4, 8, 16 };
    for (int i = 0; i < 5; ++i) {
        Button *b = new Button(tilingPanel, "x" + std::to_string(tilings[i]));
        b->setFlags(Button::RadioButton);
        b->setFixedSize(Vector2i(38, 24));
        b->setPushed(i == 0);
        const float t = (float) tilings[i];
        b->setCallback([&, t] {
            mUVTiling = t;
            repaint();
        });
        mTilingBtn[i] = b;
    }
    Widget *imagePanel = new Widget(advancedPopup);
    imagePanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 6));
    Button *loadImageBtn = new Button(imagePanel, "Load image...", ENTYPO_ICON_PICTURE);
    loadImageBtn->setCallback([&] {
        const std::string file = fileDialog(
            { {"png", "PNG"}, {"jpg", "JPEG"}, {"jpeg", "JPEG"}, {"tga", "Targa"}, {"bmp", "Bitmap"} }, false);
        if (!file.empty())
            loadUVImage(file);
    });
    Button *checkerBtn = new Button(imagePanel, "Checker");
    checkerBtn->setTooltip("Back to the UV checker of Instant Meshes");
    checkerBtn->setCallback([&] { loadUVImage(""); });
    refreshUVChecker();

    mInputInfoLabel = new Label(window, "No mesh loaded");
    mInputInfoLabel->setColor(Color(163, 163, 163, 255));
    mInputInfoLabel->setFixedWidth(218);

    section(window, "Remesh as");
    mSymmetryBox = new ComboBox(window,
        { "Triangles (6-RoSy, 6-PoSy)",
        "Quads (2-RoSy, 4-PoSy)",
        "Quads (4-RoSy, 4-PoSy)"},
        { "Triangles", "Quads (2/4)", "Quads (4/4)"}
    );
    mSymmetryBox->setFixedHeight(25);
    mSymmetryBox->setId("symmetryBox");

    mSymmetryBox->setCallback([&](int index) {
        {
        std::lock_guard<ordered_lock> lock(mRes.mutex());
        mOptimizer.stop();
        if (index == 0) {
            mOptimizer.setRoSy(6);
            mOptimizer.setPoSy(3); // TODO this should be referred to as 6 consistently (just cosmetic change)
        } else if (index == 1) {
            mOptimizer.setRoSy(2);
            mOptimizer.setPoSy(4);
        } else if (index == 2) {
            mOptimizer.setRoSy(4);
            mOptimizer.setPoSy(4);
        }
        mPureQuadBox->setEnabled(mOptimizer.posy() == 4);
        mPureQuadBox->setChecked(mOptimizer.posy() == 4);
        mSolvePositionBtn->setEnabled(false);
        mExportBtn->setEnabled(false);
        mOrientationScareBrush->setEnabled(false);
        mOrientationAttractor->setEnabled(false);
        mVisualizeBox->setSelectedIndex(0);
        mRes.resetSolution();
        }
        /* Same output face count with the new symmetry */
        applyTargetFaces(mTargetFaces, false);
        repaint();
    });

    mPureQuadBox = new CheckBox(window, "Pure quad output");
    mPureQuadBox->setTooltip("Subdivide the extracted mesh once into pure quads. "
                             "The face target accounts for it.");
    mPureQuadBox->setId("pureQuadBox");
    mPureQuadBox->setChecked(true);
    mPureQuadBox->setCallback([&](bool) { applyTargetFaces(mTargetFaces, false); });

    section(window, "Configuration");

    mExtrinsicBox = new CheckBox(window, "Extrinsic");
    mExtrinsicBox->setId("extrinsic");
    mExtrinsicBox->setCallback([&](bool value) {
        mOptimizer.setExtrinsic(value);
        mOrientationSingularityShader.resetAttribVersion("position");
        mPositionSingularityShader.resetAttribVersion("position");
    });
    mExtrinsicBox->setTooltip("Use an extrinsic smoothness energy with "
                              "automatic parameter-free alignment to geometric "
                              "features");

    mAlignToBoundariesBox = new CheckBox(window, "Align to boundaries");
    mAlignToBoundariesBox->setId("alignToBoundaries");
    mAlignToBoundariesBox->setTooltip(
        "When the mesh is not closed, ensure "
        "that boundaries of the output mesh follow those of "
        "the input mesh");
    mAlignToBoundariesBox->setCallback([&](bool) { refreshStrokes(); });

    mCreaseBox = new CheckBox(window, "Sharp creases");
    mCreaseBox->setTooltip("Don't smooth discontinuous surface "
                           "normals in CAD models and similar input data.");
    mCreaseBox->setCallback([&](bool value) {
        setCreaseAnglePrompt(value, -1);
    });

    mCreaseBox->setId("creaseBox");
    section(window, "Target");
    Widget *modePanel = new Widget(window);
    modePanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    const char *modeNames[2] = { "Faces", "% of input" };
    std::vector<Button *> modeGroup;
    for (int i = 0; i < 2; ++i) {
        Button *b = new Button(modePanel, modeNames[i]);
        b->setFlags(Button::RadioButton);
        b->setFontSize(15);
        b->setFixedSize(Vector2i(i == 0 ? 90 : 124, 26));
        b->setCallback([&, i] { mTargetMode = i; refreshTargetUI(); });
        mTargetModeBtn[i] = b;
        modeGroup.push_back(b);
    }
    for (auto b : modeGroup)
        b->setButtonGroup(modeGroup);
    mTargetModeBtn[TargetPercent]->setPushed(true);
    mTargetModeBtn[0]->setTooltip("Type an exact face count for the output mesh");
    mTargetModeBtn[1]->setTooltip("Type a percentage of the input polygon count (100% = as many faces as the input)");

    mTargetBox = new TextBox(window);
    mTargetBox->setId("targetBox");
    mTargetBox->setFixedSize(Vector2i(218, 32));
    mTargetBox->setFontSize(20);
    mTargetBox->setEditable(true);
    mTargetBox->setFormat("[0-9]*[.,]?[0-9]*");
    mTargetBox->setAlignment(TextBox::Alignment::Left);
    mTargetBox->setValue("");
    mTargetBox->setTooltip("Type the target and press Enter");
    mTargetBox->setCallback([&](const std::string &str) {
        std::string s = str;
        std::replace(s.begin(), s.end(), ',', '.');
        char *end = nullptr;
        const double value = strtod(s.c_str(), &end);
        if (s.empty() || *end != '\0' || !(value > 0) || !std::isfinite(value))
            return false;
        const bool percent = mTargetMode == TargetPercent && mInputPolygons > 0;
        applyTargetFaces((Float) (percent ? targetReference() * value / 100 : value), true);
        return true;
    });

    mTargetSlider = new Slider(window);
    mTargetSlider->setId("targetSlider");
    mTargetSlider->setFixedWidth(218);
    mTargetSlider->setHighlightColor(Color(248, 113, 113, 110));
    mTargetSlider->setTooltip("0 to 100% of the input polygons (type a value for more). "
                              "The red range needs a finer input (it will be subdivided)");
    mTargetSlider->setCallback([&](Float value) {
        mTargetFaces = targetReference() * percent_from_slider(value) / 100;
        refreshTargetUI();
    });
    mTargetSlider->setFinalCallback([&](Float value) {
        applyTargetFaces(targetReference() * percent_from_slider(value) / 100, true);
    });

    Widget *presetPanel = new Widget(window);
    presetPanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    const int presets[4] = { 25, 50, 75, 100 };
    for (int i = 0; i < 4; ++i) {
        Button *b = new Button(presetPanel, std::to_string(presets[i]) + "%");
        b->setFontSize(15);
        b->setFixedSize(Vector2i(51, 26));
        const int p = presets[i];
        b->setCallback([&, p] { applyTargetFaces(targetReference() * p / 100, true); });
        mTargetPresetBtn[i] = b;
    }

    mTargetInfo = new Label(window, "Load a mesh to set the target");
    mTargetInfo->setColor(Color(163, 163, 163, 255));
    mTargetInfo->setFixedWidth(218);

    section(window, "Orientation field");
    Widget *orientTools = new Widget(window);
    new Label(orientTools, "Tool:        ", "sans-bold");
    mOrientationComb = new ToolButton(orientTools, nvgImageIcon(ctx, comb));
    mOrientationComb->setTooltip("Orientation comb: make local adjustments to the orientation field");
    mOrientationComb->setId("orientationComb");

    //mOrientationComb->setCallback([&]() {
        //new MessageDialog(
            //this, MessageDialog::Type::Warning, "Discard singularity modifications?",
            //" New comb and contour strokes cannot be added after using the singularity attractor and scare brush."
            //" If you continue, singularity adjustments will be discarded in favor of new stroke annotations.",
            //"Continue", "Cancel", true);
    //});

    mOrientationAttractor = new ToolButton(orientTools, ENTYPO_ICON_MAGNET);
    mOrientationAttractor->setTooltip(
            "Singularity Attractor: move/create/cancel orientation singularities");
    mOrientationAttractor->setId("orientationAttractor");
    mOrientationAttractor->setCallback([&] { repaint(); } );
    mOrientationAttractor->setChangeCallback([&](bool value) { if (!value) setLevel(-1); } );

    mOrientationScareBrush = new ToolButton(orientTools, nvgImageIcon(ctx, scare));
    mOrientationScareBrush->setTooltip(
            "Singularity Scaring Brush: expel orientation singularities from a region");
    mOrientationScareBrush->setId("orientationScareBrush");

    orientTools->setLayout(
        new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 6));

    Widget *orientSingPanel = new Widget(window);
    orientSingPanel->setLayout(new BoxLayout(Orientation::Horizontal));
    mOrientationSingularityBox = new TextBox(orientSingPanel);
    mOrientationSingularityBox->setFixedSize(Vector2i(73, 25));
    mOrientationSingularityBox->setUnitsImage(nvgImageIcon(ctx, sing_dir));
    mOrientationSingularityBox->setValue("0");
    mOrientationSingularityBox->setId("orientationSingularityBox");

    new Label(orientSingPanel, "  singularities");

    Widget *flowPanel = new Widget(window);
    flowPanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 3));
    const char *flowNames[4] = { "Off", "Mono", "Direction", "Per line" };
    const char *flowTips[4] = {
        "Hide the flow lines",
        "Neutral flow lines: read the flow without color noise",
        "Cyan follows U, violet follows V (green: third direction in triangle mode)",
        "One color per line: follow a single loop around the model" };
    const int flowWidths[4] = { 38, 50, 72, 60 };
    std::vector<Button *> flowGroup;
    for (int i = 0; i < 4; ++i) {
        Button *b = new Button(flowPanel, flowNames[i]);
        b->setFlags(Button::RadioButton);
        b->setFontSize(14);
        b->setFixedSize(Vector2i(flowWidths[i], 24));
        b->setTooltip(flowTips[i]);
        /* On press, not on release: draw() syncs the pushed state every
           frame, which would unpush the button before the release */
        b->setChangeCallback([&, i](bool pushed) { if (pushed) setFlowColorMode(i); });
        mFlowModeBtn[i] = b;
        flowGroup.push_back(b);
    }
    for (auto b : flowGroup)
        b->setButtonGroup(flowGroup);
    mFlowModeBtn[0]->setPushed(true);

    mSolveOrientationBtn = new ProgressButton(window, "Solve", ENTYPO_ICON_FLASH);
    mSolveOrientationBtn->setBackgroundColor(Color(251, 146, 60, 70));
    mSolveOrientationBtn->setFixedHeight(25);
    mSolveOrientationBtn->setFlags(Button::ToggleButton);
    mSolveOrientationBtn->setId("solveOrientationBtn");
    mSolveOrientationBtn->setChangeCallback([&](bool value) {
        std::lock_guard<ordered_lock> lock(mRes.mutex());
        if (value) {
            bool pointcloud = mRes.F().size() == 0;
            mOptimizer.optimizeOrientations(mSelectedLevel);
            if (mVisualizeBox->selectedIndex() == 1)
                mVisualizeBox->setSelectedIndex(0);
            mSolvePositionBtn->setPushed(false);
            mSolvePositionBtn->setEnabled(true);
            mExportBtn->setEnabled(false);
            //mOrientationScareBrush->setEnabled(!pointcloud);
            mOrientationAttractor->setEnabled(!pointcloud && mOptimizer.rosy() == 4);
            mLayers[InputMesh]->setChecked(true);
            mLayers[FlowLines]->setChecked(!pointcloud);
            mLayers[OutputMesh]->setChecked(false);
            mLayers[OutputMeshWireframe]->setChecked(false);
            mFlowLineSlider->setEnabled(!pointcloud);
        } else {
            mOptimizer.stop();
        }
        mOptimizer.notify();
    });

    section(window, "Position field");

    Widget *uvTools = new Widget(window);
    new Label(uvTools, "Tool:        ", "sans-bold");

    mEdgeBrush = new ToolButton(uvTools, ENTYPO_ICON_BRUSH);
    mEdgeBrush->setId("edgeBrush");
    mEdgeBrush->setTooltip("Edge Brush: specify edges paths of the output mesh");

    mPositionAttractor = new ToolButton(uvTools, ENTYPO_ICON_MAGNET);
    mPositionAttractor->setId("positionAttractor");
    mPositionAttractor->setTooltip("Singularity Attractor: move/create/cancel position singularities");
    mPositionAttractor->setCallback([&] { repaint(); } );
    mPositionAttractor->setChangeCallback([&](bool value) { if (!value) setLevel(-1); } );

    mPositionScareBrush = new ToolButton(uvTools, nvgImageIcon(ctx, scare));
    mPositionScareBrush->setId("positionScareBrush");
    mPositionScareBrush->setTooltip(
            "Singularity Scaring Brush: expel position singularities from a region");

    std::vector<Button *> bgroup;
    bgroup.push_back(mOrientationComb);
    bgroup.push_back(mOrientationAttractor);
    bgroup.push_back(mOrientationScareBrush);
    bgroup.push_back(mEdgeBrush);
    bgroup.push_back(mPositionAttractor);
    bgroup.push_back(mPositionScareBrush);

    for (auto b : bgroup)
        b->setButtonGroup(bgroup);

    uvTools->setLayout(
        new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 6));

    Widget *posSingPanel = new Widget(window);
    posSingPanel->setLayout(new BoxLayout(Orientation::Horizontal));
    mPositionSingularityBox = new TextBox(posSingPanel);
    mPositionSingularityBox->setFixedSize(Vector2i(73, 25));
    mPositionSingularityBox->setUnitsImage(nvgImageIcon(ctx, sing_pos));
    mPositionSingularityBox->setValue("0");
    mPositionSingularityBox->setId("positionSingularityBox");
    new Label(posSingPanel, "  singularities");

    mSolvePositionBtn = new ProgressButton(window, "Solve", ENTYPO_ICON_FLASH);
    mSolvePositionBtn->setBackgroundColor(Color(251, 146, 60, 70));
    mSolvePositionBtn->setFixedHeight(25);
    mSolvePositionBtn->setEnabled(false);
    mSolvePositionBtn->setFlags(Button::ToggleButton);
    mSolvePositionBtn->setId("solvePositionBtn");
    mSolvePositionBtn->setChangeCallback([&](bool value) {
        std::lock_guard<ordered_lock> lock(mRes.mutex());
        if (value) {
            bool pointcloud = mRes.F().size() == 0;
            mOptimizer.optimizePositions(mSelectedLevel);
            mSolveOrientationBtn->setPushed(false);
            mSolveOrientationBtn->setEnabled(true);
            mPositionAttractor->setEnabled(!pointcloud && mOptimizer.rosy() == 4 && mOptimizer.posy() == 4);
            mExportBtn->setEnabled(true);
            mSaveBtn->setEnabled(false);
            mSwitchBtn->setEnabled(false);
            mVisualizeBox->setSelectedIndex(1);
            mLayers[InputMesh]->setChecked(true);
            mLayers[FlowLines]->setChecked(false);
            mLayers[OutputMesh]->setChecked(false);
            mLayers[OutputMeshWireframe]->setChecked(false);
            mFlowLineSlider->setEnabled(false);
            repaint();
        } else {
            mOptimizer.stop();
        }
        mOptimizer.notify();
    });

    new Label(window, "", "sans-bold");

    mExportBtn = new PopupButton(window, "Export mesh", ENTYPO_ICON_EXPORT);
    mExportBtn->setBackgroundColor(Color(251, 146, 60, 255));
    mExportBtn->setTextColor(Color(26, 26, 26, 255));
    mExportBtn->setId("exportBtn");
    Popup *exportPopup = mExportBtn->popup();
    exportPopup->setAnchorHeight(307);
    exportPopup->setLayout(new GroupLayout());

    section(exportPopup, "Smoothing iterations");
    Widget *smoothPanel = new Widget(exportPopup);
    smoothPanel->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 20));
    mSmoothSlider = new Slider(smoothPanel);
    mSmoothSlider->setValue(0.5f);
    mSmoothSlider->setId("mSmoothSlider");
    mSmoothSlider->setFixedWidth(80);

    mSmoothBox = new TextBox(smoothPanel);
    mSmoothBox->setFixedSize(Vector2i(50, 25));
    mSmoothBox->setId("smoothBox");
    std::string smoothTooltip = "To increase the mesh uniformity, Laplacian "
                                "smoothing and reprojection steps can be performed "
                                "as a post process";
    mSmoothBox->setTooltip(smoothTooltip);
    mSmoothSlider->setTooltip(smoothTooltip);

    mSmoothSlider->setCallback([&](Float value) {
        mSmoothBox->setValue(std::to_string((int) std::round(value * 10)));
    });

    section(exportPopup, "UVs of the saved mesh");
    mExportUVBox = new DropDown(exportPopup, { "None", "Transfer", "Unwrap" });
    mExportUVBox->setTooltip("Transfer: the UVs of the input, island by island. Unwrap: new UVs (xatlas). "
                             "The same setting as UVs in the Outliner.");
    mExportUVBox->setCallback([&](int i) {
        mUVBox->setSelectedIndex(i);
        setDirty();
    });

    section(exportPopup, "Actions");
    Button *generateBtn = new Button(exportPopup, "Extract mesh", ENTYPO_ICON_FLASH);
    generateBtn->setBackgroundColor(Color(251, 146, 60, 70));
    generateBtn->setId("generateMeshBtn");
    generateBtn->setCallback([&]() {
        extractMesh();
        mSaveBtn->setEnabled(true);
        mSwitchBtn->setEnabled(true);
    });

    mSwitchBtn = new Button(exportPopup, "Show output", ENTYPO_ICON_SHUFFLE);
    mSwitchBtn->setTooltip("Switches between input and output mesh views");
    mSwitchBtn->setId("mSwitchBtn");
    mSwitchBtn->setCallback([&]() {
        keyboardEvent(GLFW_KEY_BACKSLASH, 0, GLFW_PRESS, 0);
    });

    mSaveBtn = new Button(exportPopup, "Save ...", ENTYPO_ICON_SAVE);
    mSaveBtn->setBackgroundColor(Color(251, 146, 60, 255));
    mSaveBtn->setTextColor(Color(26, 26, 26, 255));
    mSaveBtn->setId("saveMeshBtn");
    mSaveBtn->setCallback([&]() { exportMesh(); });

    section(exportPopup, "Advanced");
    Button *consensusGraphBtn = new Button(exportPopup, "Consensus graph", ENTYPO_ICON_FLOW_TREE);
    consensusGraphBtn->setId("consensusGraphBtn");
    consensusGraphBtn->setTooltip("Visualize the graph of position integer values");
    consensusGraphBtn->setCallback([&]() {
        extractConsensusGraph();
    });

#ifdef VISUALIZE_ERROR
    mGraph = new Graph(window, "Energy");
#endif
    Button *about = new Button(window->buttonPanel(), "", ENTYPO_ICON_INFO);
    about->setCallback([&,ctx]() {
        auto dlg = new MessageDialog(
            this, MessageDialog::Type::Information, "About " INSTANT_MESHES_TITLE,
            INSTANT_MESHES_TITLE ", MattRM2 fork: native Alembic and USD support, per-mesh "
            "remeshing, percentage targets and the Matt Dark interface "
            "(github.com/MattRM2/instant-meshes).\n\n"
            "Instant Meshes is freely available under a BSD-style license. "
            "If you use the meshes obtained with this software, we kindly "
            "request that you acknowledge this and link to the project page at\n\n"
            "\thttp://igl.ethz.ch/projects/instant-meshes/\n\n"
            "In the context of scientific articles or books, please cite paper\n\n"
            "Instant Field-Aligned Meshes\n"
            "Wenzel Jakob, Marco Tarini, Daniele Panozzo, Olga Sorkine-Hornung\n"
            "In ACM Transactions on Graphics (Proceedings of SIGGRAPH Asia 2015)\n");
        dlg->messageLabel()->setFixedWidth(550);
        dlg->messageLabel()->setFontSize(20);
        performLayout(ctx);
        dlg->center();
    });

    mAboutBtn = about;
    loadPreferences();
    buildOutliner();
    buildMenus();
    performLayout(ctx);
    layoutOutliner();

    mProgress = std::bind(&Viewer::showProgress, this, _1, _2);
    mOperationStart = mLastProgressMessage = glfwGetTime();
    resetState();

    /* the window's close button asks first when there are unsaved changes */
    static Viewer *self;
    self = this;
    glfwSetWindowCloseCallback(mGLFWWindow, [](GLFWwindow *w) {
        if (self && !self->closeRequested())
            glfwSetWindowShouldClose(w, GL_FALSE);
    });
    updateTitle();
}

Viewer::~Viewer() {
    mCancel = true;
    if (mWorker.joinable())
        mWorker.join();
    if (mBVH)
        delete mBVH;
    mOptimizer.shutdown();
    mRes.free();
    mPointShader24.free();
    mPointShader63.free();
    mPointShader44.free();
    mMeshShader24.free();
    mMeshShader63.free();
    mMeshShader44.free();
    mOrientationFieldShader.free();
    mPositionFieldShader.free();
    mOrientationSingularityShader.free();
    mPositionSingularityShader.free();
    mFlowLineShader.free();
    mStrokeShader.free();
    mHighlightShader.free();
    mInputUVShader.free();
    mOutputMeshWireframeShader.free();
    mOutputMeshShader.free();
    mFBO.free();
}

void Viewer::draw(NVGcontext *ctx) {
    pollWorker();
    const bool flow = mLayers[FlowLines]->checked();
    for (int i = 0; i < 4; ++i) {
        mFlowModeBtn[i]->setPushed(i == (flow ? mFlowColorMode : 0));
        mFlowModeBtn[i]->setEnabled(mLayers[FlowLines]->enabled());
    }

    if (mRes.levels() == 0) {
        int appIcon = nvgImageIcon(ctx, instantmeshes);
        int size = mSize.norm()/2;

        NVGpaint imgPaint =
            nvgImagePattern(ctx, (mSize[0] - size) / 2, (mSize[1] - size) / 2,
                            size, size, 0, appIcon, 1.0f);
        nvgBeginPath(ctx);
        nvgRect(ctx, (mSize[0] - size) / 2, (mSize[1] - size) / 2, size, size);
        nvgFillPaint(ctx, imgPaint);
        nvgFill(ctx);
    }

    Screen::draw(ctx);
    drawModeBanner(ctx);
    mMenuBar.draw(ctx, mSize.x());
}

/* What the viewport shows, with a scene open: the whole scene (all its
   meshes merged into one) or one mesh alone */
void Viewer::drawModeBanner(NVGcontext *ctx) {
    if (!mProject || mRes.levels() == 0)
        return;
    std::string text, hint;
    if (mOpenObject >= 0) {
        text = "MESH: " + base_name(mProject->objects[(size_t) mOpenObject].mesh.path) + " (alone)";
        hint = "Use viewport result keeps the extracted mesh for this mesh";
    } else {
        text = "WHOLE SCENE: all meshes merged into one";
        hint = "Use viewport result splits the extracted mesh back into the scene's meshes";
    }
    nvgSave(ctx);
    nvgFontFace(ctx, "sans-bold");
    nvgFontSize(ctx, 16);
    float b[4];
    nvgTextBounds(ctx, 0, 0, text.c_str(), nullptr, b);
    nvgFontFace(ctx, "sans");
    nvgFontSize(ctx, 13);
    float h[4];
    nvgTextBounds(ctx, 0, 0, hint.c_str(), nullptr, h);
    const float w = std::max(b[2] - b[0], h[2] - h[0]) + 32, x = (mSize.x() - w) * 0.5f, y = MenuBar::Height + 10;
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, x, y, w, 44, 6);
    nvgFillColor(ctx, Color(26, 26, 26, 215));
    nvgFill(ctx);
    nvgStrokeColor(ctx, mOpenObject >= 0 ? Color(251, 146, 60, 200) : Color(110, 110, 110, 200));
    nvgStrokeWidth(ctx, 1);
    nvgStroke(ctx);
    nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    nvgFontFace(ctx, "sans-bold");
    nvgFontSize(ctx, 16);
    nvgFillColor(ctx, mOpenObject >= 0 ? Color(251, 146, 60, 255) : Color(245, 245, 245, 255));
    nvgText(ctx, mSize.x() * 0.5f, y + 15, text.c_str(), nullptr);
    nvgFontFace(ctx, "sans");
    nvgFontSize(ctx, 13);
    nvgFillColor(ctx, Color(160, 160, 160, 255));
    nvgText(ctx, mSize.x() * 0.5f, y + 32, hint.c_str(), nullptr);
    nvgRestore(ctx);
}

bool Viewer::resizeEvent(const Vector2i &size) {
    if (mFBO.ready())
        mFBO.free();
    int nSamples = 4;

    if (strstr((const char *)glGetString(GL_VENDOR), "Intel") != nullptr) {
        cout << "Detected Intel HD Graphics card, disabling MSAA as a precaution .." << endl;
        nSamples = 1;
    }

    mFBO.init(mFBSize, nSamples);
    mCamera.arcball.setSize(mSize);
    layoutOutliner();
    repaint();
    return true;
}

void Viewer::applyMattDarkTheme() {
    /* nanogui widgets look their fonts up by name ("sans", "sans-bold") and
       NanoVG keeps the first font registered under a name: a fresh NanoVG
       context gets Poppins before the theme registers Roboto, so every
       widget draws with Poppins. Same context flags as nanogui::Screen. */
    GLint stencilBits = 0, samples = 0;
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_STENCIL,
        GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE, &stencilBits);
    glGetIntegerv(GL_SAMPLES, &samples);
    int flags = 0;
    if (stencilBits >= 8)
        flags |= NVG_STENCIL_STROKES;
    if (samples <= 1)
        flags |= NVG_ANTIALIAS;

    NVGcontext *ctx = nvgCreateGL3(flags);
    if (!ctx)
        return;   /* keep the default look */
    if (nvgCreateFontMem(ctx, "sans", poppins_regular_ttf, (int) poppins_regular_ttf_size, 0) < 0 ||
        nvgCreateFontMem(ctx, "sans-bold", poppins_semibold_ttf, (int) poppins_semibold_ttf_size, 0) < 0) {
        nvgDeleteGL3(ctx);
        return;
    }

    nanogui::Theme *t = new nanogui::Theme(ctx);
    t->mStandardFontSize = 16;
    t->mButtonFontSize = 17;
    t->mTextBoxFontSize = 17;
    t->mWindowCornerRadius = 6;
    t->mWindowHeaderHeight = 32;
    t->mWindowDropShadowSize = 14;
    t->mButtonCornerRadius = 5;

    t->mDropShadow = Color(0, 0, 0, 170);
    t->mBorderDark = Color(15, 15, 15, 255);
    t->mBorderLight = Color(51, 51, 51, 255);
    t->mBorderMedium = Color(40, 40, 40, 255);
    t->mTextColor = Color(245, 245, 245, 235);
    t->mDisabledTextColor = Color(136, 136, 136, 200);
    t->mTextColorShadow = Color(0, 0, 0, 110);
    t->mIconColor = t->mTextColor;

    t->mButtonGradientTopUnfocused = Color(46, 46, 46, 255);
    t->mButtonGradientBotUnfocused = Color(40, 40, 40, 255);
    t->mButtonGradientTopFocused = Color(58, 58, 58, 255);
    t->mButtonGradientBotFocused = Color(50, 50, 50, 255);
    t->mButtonGradientTopPushed = Color(122, 70, 28, 255);
    t->mButtonGradientBotPushed = Color(98, 56, 22, 255);

    t->mWindowFillUnfocused = Color(37, 37, 37, 245);
    t->mWindowFillFocused = Color(37, 37, 37, 250);
    t->mWindowTitleUnfocused = Color(253, 186, 116, 210);
    t->mWindowTitleFocused = Color(251, 146, 60, 255);
    t->mWindowHeaderGradientTop = Color(32, 32, 32, 255);
    t->mWindowHeaderGradientBot = Color(28, 28, 28, 255);
    t->mWindowHeaderSepTop = Color(51, 51, 51, 255);
    t->mWindowHeaderSepBot = Color(17, 17, 17, 255);
    t->mWindowPopup = Color(37, 37, 37, 255);
    t->mWindowPopupTransparent = Color(37, 37, 37, 0);

    nvgDeleteGL3(mNVGContext);
    mNVGContext = ctx;
    setTheme(t);
}

void Viewer::setTargetPercent(Float percent) {
    if (mInputPolygons > 0 && percent > 0)
        applyTargetFaces(targetReference() * percent / 100, true);
}

Float Viewer::facesPerVertex() const {
    /* Quads: about one face per vertex, 4 after the pure quad subdivision;
       triangles: about two faces per vertex */
    if (mOptimizer.posy() == 4)
        return mPureQuadBox->checked() ? 4 : 1;
    return 2;
}

Float Viewer::targetReference() const {
    if (mInputPolygons > 0)
        return (Float) mInputPolygons;
    return (Float) std::max<int64_t>(1, (int64_t) mRes.V().cols());
}

void Viewer::applyTargetFaces(Float faces, bool prompt) {
    if (!mRes.levels() || !(faces > 0))
        return;
    const Float v = std::min((Float) 1e9, std::max((Float) 1, std::round(faces / facesPerVertex())));
    if (prompt)
        setTargetVertexCountPrompt((uint32_t) v);
    else
        setTargetVertexCount((uint32_t) v);
}

void Viewer::refreshTargetUI() {
    const bool hasData = mRes.levels() > 0;
    const Float ref = targetReference();
    const Float pct = mTargetFaces / ref * 100;
    const bool percent = mTargetMode == TargetPercent && mInputPolygons > 0;
    char tmp[32];
    snprintf(tmp, sizeof(tmp), pct >= 10 ? "%.0f" : "%.1f", pct);
    const std::string pctText = tmp;

    if (!hasData) {
        mTargetBox->setValue("");
        mTargetBox->setUnits(percent ? "%" : "faces");
        mTargetInfo->setCaption("Load a mesh to set the target");
    } else if (percent) {
        mTargetBox->setValue(pctText);
        mTargetBox->setUnits("%");
        mTargetInfo->setCaption("~ " + group_thousands((uint64_t) std::round(mTargetFaces)) + " faces");
    } else {
        mTargetBox->setValue(std::to_string((uint64_t) std::round(mTargetFaces)));
        mTargetBox->setUnits("faces");
        if (mInputPolygons > 0)
            mTargetInfo->setCaption(pctText + "% of " + group_thousands(mInputPolygons) + " input faces");
        else
            mTargetInfo->setCaption(group_thousands((uint64_t) mRes.V().cols()) + " input points");
    }
    mTargetModeBtn[TargetFaces]->setPushed(!percent);
    mTargetModeBtn[TargetPercent]->setPushed(percent);
    mTargetModeBtn[TargetPercent]->setEnabled(mInputPolygons > 0);
    mTargetSlider->setValue(slider_from_percent(pct));

    /* Red range: targets the input is too coarse for (it gets subdivided) */
    if (hasData && std::isfinite(mUnsafeVertexCount)) {
        const Float s = slider_from_percent(mUnsafeVertexCount * facesPerVertex() / ref * 100);
        mTargetSlider->setHighlightedRange(s < 1 ? std::make_pair(s, 1.f) : std::make_pair(0.f, 0.f));
    } else {
        mTargetSlider->setHighlightedRange(std::make_pair(0.f, 0.f));
    }

    const int presets[4] = { 25, 50, 75, 100 };
    for (int i = 0; i < 4; ++i) {
        mTargetPresetBtn[i]->setEnabled(hasData && mInputPolygons > 0);
        mTargetPresetBtn[i]->setBackgroundColor(hasData && std::abs(pct - presets[i]) < 0.5f
            ? Color(251, 146, 60, 90) : Color(0, 0));
    }
}

void Viewer::setFlowColorMode(int mode) {
    if (mode == 0) {
        mLayers[FlowLines]->setChecked(false);
    } else {
        mFlowColorMode = mode;
        mLayers[FlowLines]->setChecked(true);
        /* iterationsQ is 0 after a first solve, -1 before (rejected there) */
        traceFlowLines();
    }
    mFlowLineSlider->setEnabled(mLayers[FlowLines]->checked());
    repaint();
}

void Viewer::setSymmetry(int rosy, int posy) {
    if (rosy == 6 && posy == 3)
        mSymmetryBox->setSelectedIndex(0);
    else if (rosy == 2 && posy == 4)
        mSymmetryBox->setSelectedIndex(1);
    else if (rosy == 4 && posy == 4)
        mSymmetryBox->setSelectedIndex(2);
    else
        throw std::runtime_error("Selected RoSy/PoSy combination is not supported by the user interface");
    mPureQuadBox->setEnabled(posy == 4);
    mPureQuadBox->setChecked(posy == 4);
    mPositionAttractor->setEnabled(false);
    mOrientationAttractor->setEnabled(false);
    mOptimizer.setRoSy(rosy);
    mOptimizer.setPoSy(posy);
}

void Viewer::setExtrinsic(bool extrinsic) {
    mExtrinsicBox->setChecked(extrinsic);
    mOptimizer.setExtrinsic(extrinsic);
}

void Viewer::setLevel(int level) {
    mSelectedLevel = level;
    if (level < 0)
        mHierarchyLevelBox->setValue("Automatic");
    else
        mHierarchyLevelBox->setValue(std::to_string(level));
    if (mVisualizeBox->selectedIndex() == 2 /* Hierarchy */)
        refreshColors();
    std::lock_guard<ordered_lock> lock(mRes.mutex());
    mOptimizer.setLevel(level);
    if (level == -1)
        mOptimizer.stop();
}

void Viewer::setTargetScale(Float scale) {
    if (!mRes.levels())
        return;
    int posy = mOptimizer.posy();
    Float face_area = posy == 4 ? (scale*scale) : (std::sqrt(3.f)/4.f*scale*scale);
    uint32_t face_count = mMeshStats.mSurfaceArea / face_area;
    uint32_t vertex_count = posy == 4 ? face_count : (face_count / 2);
    setTargetVertexCount(vertex_count);
    std::lock_guard<ordered_lock> lock(mRes.mutex());
    mRes.setScale(scale);
}

void Viewer::setTargetVertexCount(uint32_t v) {
    if (!mRes.levels())
        return;
    mTargetFaces = v * facesPerVertex();
    refreshTargetUI();

    int posy = mOptimizer.posy();
    int face_count = posy == 4 ? v : (v * 2);
    Float face_area = mMeshStats.mSurfaceArea / face_count;
    Float scale = posy == 4 ? std::sqrt(face_area) : (2*std::sqrt(face_area * std::sqrt(1.f/3.f)));

    std::lock_guard<ordered_lock> lock(mRes.mutex());
    mRes.setScale(scale);
}

void Viewer::setTargetVertexCountPrompt(uint32_t v) {
    const Float safe = mUnsafeVertexCount;
    if (v <= safe || mRes.F().size() == 0) {
        setTargetVertexCount(v);
        return;
    }

    MessageDialog *msg = new MessageDialog(
        this, MessageDialog::Type::Question, "Change target vertex count?",
        "The input has insufficient resolution to generate a mesh with the selected vertex count. "
        "It can be subdivided to a finer resolution, but any current edits will be lost. Proceed?",
        "Yes", "No", true);

    msg->setCallback([&, v, safe](int button) {
        if (button == 0) {
            Arcball savedArcball = mCamera.arcball;
            Float savedZoom = mCamera.zoom;
            Vector3f savedTranslation = mCamera.modelTranslation;
            loadInput(mFilename, mCreaseAngle, -1, -1, v, mOptimizer.rosy(), mOptimizer.posy());
            mCamera.arcball = savedArcball;
            mCamera.zoom = savedZoom;
            mCamera.modelTranslation = savedTranslation;
        } else {
            setTargetVertexCount((uint32_t) safe);
        }
    });
}

void Viewer::setCreaseAnglePrompt(bool enabled, Float value) {
    MessageDialog *msg = new MessageDialog(
        this, MessageDialog::Type::Question, "Change crease settings?",
        "Changes to the crease settings require the mesh to be reloaded. Any "
        "current edits will be lost. Proceed?",
        "Yes", "No", true);

    msg->setCallback([&, value, enabled](int button) {
        if (button == 0) {
            Arcball savedArcball = mCamera.arcball;
            Float savedZoom = mCamera.zoom;
            Vector3f savedTranslation = mCamera.modelTranslation;
            loadInput(
                mFilename, enabled ? (value < 0 ? 20 : value) : (Float) -1.0f,
                mRes.scale(), -1, -1, mOptimizer.rosy(), mOptimizer.posy());
            mCamera.arcball = savedArcball;
            mCamera.zoom = savedZoom;
            mCamera.modelTranslation = savedTranslation;
        } else {
            if (value == -1) {
                mCreaseBox->setChecked(!enabled);
            } else {
                mCreaseAngleSlider->setValue(mCreaseAngle / 90.0f);
                mCreaseAngleBox->setValue(std::to_string((int) mCreaseAngle));
            }
        }
    });
}

Vector3f compat_cross(const Vector3f &q, const Vector3f &ref, const Vector3f &n) {
    Vector3f t = n.cross(q);
    Float dp0 = q.dot(ref), dp1 = t.dot(ref);
    if (std::abs(dp0) > std::abs(dp1))
        return q * signum(dp0);
    else
        return t * signum(dp1);
}

Vector3f compat_uv(const Vector3f &o, const Vector3f &ref, const Vector3f &q, const Vector3f &t, Float scale, Float inv_scale) {
    Vector3f d = ref - o;
    return o +
       q * std::round(q.dot(d) * inv_scale) * scale +
       t * std::round(q.dot(d) * inv_scale) * scale;
}

bool Viewer::keyboardEvent(int key, int scancode, int event, int modifiers) {
    /* the focused widget first (a text box: Backspace, Delete, Enter,
       arrows), then the shortcuts of the application */
    if (Screen::keyboardEvent(key, scancode, event, modifiers))
        return true;
    if (event == GLFW_PRESS) {
        if (key == GLFW_KEY_ESCAPE && mMenuBar.close())
            return true;
        if (modifiers & GLFW_MOD_CONTROL) {
            const bool shift = (modifiers & GLFW_MOD_SHIFT) != 0;
            if (key == 'N') {
                newProject();
                return true;
            } else if (key == 'O') {
                openFile("");
                return true;
            } else if (key == 'S') {
                saveProject(shift);
                return true;
            } else if (key == 'Q') {
                if (closeRequested())
                    glfwSetWindowShouldClose(mGLFWWindow, GL_TRUE);
                return true;
            }
        }
        if (modifiers == 0 && (key == 'F' || key == GLFW_KEY_KP_DECIMAL)) {
            frameSelection();
            return true;
        }
#if DEV_MODE
        if (key == GLFW_KEY_SPACE && mRes.levels() > 0) {
            if (mSolvePositionBtn->enabled()) {
                mSolvePositionBtn->setPushed(true);
                mSolvePositionBtn->changeCallback()(true);
            } else {
                mSolveOrientationBtn->setPushed(true);
                mSolveOrientationBtn->changeCallback()(true);
            }
        } else if (key == GLFW_KEY_UP) {
            mCamera.viewAngle -= 1;
            cout << "fov = " << mCamera.viewAngle << endl;
            repaint();
            return true;
        } else if (key == GLFW_KEY_DOWN) {
            mCamera.viewAngle += 1;
            cout << "fov = " << mCamera.viewAngle << endl;
            repaint();
            return true;
        } else if (key == '/') {
            const int supersampling = 8;
            mBackground.setConstant(1.f);
            mBaseColor = Vector3f(.312f, .39f, .546f);
            mSpecularColor = Vector3f::Constant(0.5f);
            Vector3f edgeFactor = Vector3f::Constant(0.95f).array() / mBaseColor.array();
            mEdgeFactor0 = mEdgeFactor1 = mEdgeFactor2 = edgeFactor;
            mInteriorFactor.setConstant(1.0f);
            mSize *= supersampling;
            mFBSize *= supersampling;
            mFBO.free();
            mFBO.init(mFBSize, 1);
            glViewport(0, 0, mFBSize[0], mFBSize[1]);
            repaint();
            mSize /= supersampling;
            mFBSize /= supersampling;
            Timer<> timer;
            cout << "Rendering .. ";
            cout.flush();
            while (mNeedsRepaint)
                drawContents();
            cout << "done. (took " << timeString(timer.value()) << ")" << endl;
            mFBO.downloadTGA("screenshot.tga");
            glViewport(0, 0, mFBSize[0], mFBSize[1]);
            resizeEvent(mSize);
        } else if (key == 'M') {
            renderMitsuba();
        } else if (key == 'F') {
            setFloorPosition();
        }
#endif
        if ((key >= '0' && key <= '9') || key == '-' || key == '=') {
            int idx = key - '1';
            if (key == '0')
                idx = 9;
            if (key == '-')
                idx = 10;
            if (key == '=')
                idx = 11;
            if (modifiers == GLFW_MOD_CONTROL) {
                mCameraSnapshots[idx] = mCamera;
                return true;
            } else if (modifiers == GLFW_MOD_SHIFT) {
                mCamera = mCameraSnapshots[idx];
                repaint();
                return true;
            }
            if (!mLayers[idx]->enabled())
                return false;
            mLayers[idx]->setChecked(!mLayers[idx]->checked());
            mOrientationFieldSizeSlider->setEnabled(mLayers[OrientationField]->checked());
            mOrientationFieldSingSizeSlider->setEnabled(mLayers[OrientationFieldSingularities]->checked());
            mPositionFieldSingSizeSlider->setEnabled(mLayers[PositionFieldSingularities]->checked());
            mFlowLineSlider->setEnabled(mLayers[FlowLines]->checked());
            repaint();
        } else if (key == GLFW_KEY_BACKSLASH) {
            bool inputMesh = mLayers[InputMesh]->checked();
            mLayers[InputMesh]->setChecked(!inputMesh);
            mLayers[InputMeshWireframe]->setChecked(false);
            mLayers[OutputMesh]->setChecked(inputMesh);
            mLayers[OutputMeshWireframe]->setChecked(inputMesh);
            if (mLayers[InputMesh]->checked())
                mSwitchBtn->setCaption("Show output");
            else
                mSwitchBtn->setCaption("Show input");
            repaint();
        } else if (key == 'L') {
            try {
                loadState("state.ply");
            } catch (const std::exception &ex) {
                cout << "Could not load current state: "<< ex.what() << endl;
            }
        } else if (key == 'S') {
            try {
                saveState("state.ply");
            } catch (const std::exception &ex) {
                cout << "Could not save current state: "<< ex.what() << endl;
            }
        }
    }
    return false;
}

void Viewer::setFloorPosition() {
    Eigen::Matrix4f model, view, proj;
    computeCameraMatrices(model, view, proj);

    auto transform_point = [&](const Vector3f &v) {
        Eigen::Matrix<float, 4, 1> v2;
        v2 << v.cast<float>(), 1;
        return Vector3f((model * v2).head<3>());
    };

    cout << "Computing floor .. " << endl;
    AABB aabb;
    for (uint32_t i=0; i<mRes.size(); ++i)
        aabb.expandBy(transform_point(mRes.V().col(i)));
    Vector3f floorAxis1 = Vector3f(aabb.max.x() - aabb.min.x(), 0, 0);
    Vector3f floorAxis2 = Vector3f(0, 0, aabb.max.z() - aabb.min.z());
    Vector3f floorCenter =
        Vector3f(.5f * (aabb.max.x() + aabb.min.x()), aabb.min.y(),
                 .5f * (aabb.max.z() + aabb.min.z()));

    mFloor.col(0) << 20 * floorAxis1, 0;
    mFloor.col(1) << 20 * floorAxis2, 0;
    mFloor.col(2) << floorAxis2.cross(floorAxis1).normalized(), 0;
    mFloor.col(3) << floorCenter, 1;

    mFloor = (model.cast<Float>().inverse() * mFloor).eval();
}

void Viewer::renderMitsuba() {
    if (mRes.levels() == 0)
        return;

    int rosy = mOptimizer.rosy(), posy = mOptimizer.posy();

    if (mLayers[InputMesh]->checked()) {
        MatrixXu F;
        MatrixXf V, N, Nd, C, UV, Q, O;

        mMeshShader44.bind();
        mMeshShader44.downloadAttrib("indices", F);
        mMeshShader44.downloadAttrib("position", V);
        mMeshShader44.downloadAttrib("tangent", Q);
        mMeshShader44.downloadAttrib("uv", O);

        {
            if (mUseHalfFloats) {
                Eigen::Matrix<half_float::half, Eigen::Dynamic, Eigen::Dynamic> Np, Npd;
                mMeshShader44.downloadAttrib("normal", Np);
                N = Np.cast<Float>();
                if (mMeshShader44.hasAttrib("normal_data")) {
                    mMeshShader44.downloadAttrib("normal_data", Npd);
                    Nd = Npd.cast<Float>();
                } else {
                    Nd = N;
                }
            } else {
                mMeshShader44.downloadAttrib("normal", N);
                if (mMeshShader44.hasAttrib("normal_data"))
                    mMeshShader44.downloadAttrib("normal_data", Nd);
                else
                    Nd = N;
            }
            MatrixXu8 Cp;
            mMeshShader44.downloadAttrib("color", Cp);
            C = Cp.cast<Float>() * (1.f / 255.f);
        }

        if (mVisualizeBox->selectedIndex() == 1) {
            {
                std::vector<MatrixXf> V_props = { std::move(V), std::move(N), std::move(Nd), std::move(C), std::move(Q), std::move(O) };
                replicate_vertices(F, V_props);
                V = std::move(V_props[0]);
                N = std::move(V_props[1]);
                Nd = std::move(V_props[2]);
                C = std::move(V_props[3]);
                Q = std::move(V_props[4]);
                O = std::move(V_props[5]);
            }

            auto compat_orientation = compat_orientation_intrinsic_2;
            if (rosy == 4)
                compat_orientation = compat_orientation_intrinsic_4;
            else if (rosy == 6)
                compat_orientation = compat_orientation_intrinsic_6;

            auto compat_position = compat_position_intrinsic_3;
            if (posy == 4)
                compat_position = compat_position_intrinsic_4;

            Float scale = mRes.scale(), inv_scale = 1/mRes.scale();

            UV.resize(2, F.cols() * 3);

            tbb::parallel_for(
                tbb::blocked_range<uint32_t>(0u, (uint32_t) F.cols(), GRAIN_SIZE),
                [&](const tbb::blocked_range<uint32_t> &range) {
                for (uint32_t f = range.begin(); f != range.end(); ++f) {
                        uint32_t i0 = F(0, f), i1 = F(1, f), i2 = F(2, f);

                        Vector3f q[3] = { Q.col(i0), Q.col(i1), Q.col(i2) };
                        Vector3f n[3] = { Nd.col(i0), Nd.col(i1), Nd.col(i2) };
                        Vector3f o[3] = { O.col(i0), O.col(i1), O.col(i2) };
                        Vector3f v[3] = { V.col(i0), V.col(i1), V.col(i2) };
                        Vector3f fn = (v[1] - v[0]).cross(v[2] - v[0]).normalized();

                        for (int i=0; i<3; ++i) {
                            q[i] = rotate_vector_into_plane(q[i], n[i], fn);
                            o[i] = rotate_vector_into_plane(o[i]-v[i], n[i], fn) + v[i];
                        }

                        for (int i=1; i<3; ++i) {
                            q[i] = compat_orientation(q[0], fn, q[i], fn).second;
                            o[i] = compat_position(v[0], fn, q[0], o[0],
                                                   v[i], fn, q[i], o[i],
                                                   scale, inv_scale).second;
                        }

                        for (int i=0; i<3; ++i) {
                            Vector3f rel = v[i] - o[i];
                            UV.col(f*3+i) = Vector2f(
                                rel.dot(q[i]) * inv_scale,
                                rel.dot(fn.cross(q[i])) * inv_scale
                            );
                        }
                    }
                }
            );
        }
        write_ply("scene_input.ply", F, V, N, MatrixXf(), UV, C);
    }

    if (mLayers[OutputMesh]->checked() && mF_extracted.size() > 0) {
        std::vector<MatrixXf> V_props = { mV_extracted };
        MatrixXu F = mF_extracted;
        replicate_vertices(F, V_props);
        MatrixXf V = std::move(V_props[0]);
        MatrixXf N(3, F.size());
        for (uint32_t i=0; i<F.cols(); ++i) {
            for (uint32_t j=0; j<F.rows(); ++j)
                N.col(F.rows()*i+j) = mNf_extracted.col(i);
        }
        write_ply("scene_output.ply", F, V, N);
    }

    if (mLayers[FlowLines]->checked()) {
        MatrixXu F;
        MatrixXf V;
        MatrixXu8 Cp;
        mFlowLineShader.bind();
        mFlowLineShader.downloadAttrib("indices", F);
        mFlowLineShader.downloadAttrib("position", V);
        mFlowLineShader.downloadAttrib("color", Cp);
        MatrixXf C = Cp.cast<Float>() * (1.f / 255.f);
        write_ply("scene_flowlines.ply", F, V, MatrixXf(), MatrixXf(), MatrixXf(), C);
    }

    if (mLayers[BrushStrokes]->checked()) {
        MatrixXu F;
        MatrixXf V;
        MatrixXu8 Cp;
        mStrokeShader.bind();
        mStrokeShader.downloadAttrib("indices", F);
        mStrokeShader.downloadAttrib("position", V);
        mStrokeShader.downloadAttrib("color", Cp);
        MatrixXf C = Cp.cast<Float>() * (1.f / 255.f);
        write_ply("scene_brushstrokes.ply", F, V, MatrixXf(), MatrixXf(), MatrixXf(), C);
    }

    Eigen::Matrix4f model, view, proj;
    computeCameraMatrices(model, view, proj);
    auto mat_str = [](const Eigen::Matrix4f &m) {
        std::ostringstream oss;
        for (uint32_t i=0; i<4; ++i)
            for (uint32_t j=0; j<4; ++j)
                oss << m(i, j) << " ";
        return oss.str();
    };

    auto transform_point = [&](const Vector3f &v) {
        Eigen::Matrix<float, 4, 1> v2;
        v2 << v.cast<float>(), 1;
        return Vector3f((model * v2).head<3>());
    };

    auto transform_vector = [&](const Vector3f &v) {
        Eigen::Matrix<float, 4, 1> v2;
        v2 << v.cast<float>(), 0;
        return Vector3f((model * v2).head<3>());
    };

    if ((mFloor.array() == 0).all())
        setFloorPosition();

    Vector3f cameraPos = Vector3f((view.inverse() * Eigen::Vector4f(0.0f, 0.0f, 0.0f, 1.0f)).head<3>());
    AABB aabb;
    for (uint32_t i=0; i<mRes.size(); ++i)
        aabb.expandBy(transform_point(mRes.V().col(i)));
    Float focusDistance = (cameraPos - aabb.center()).norm();

    const Vector3f base_color = Vector3f(.312f, .39f, .546f);
    const Vector3f finalmesh_color = Vector3f::Constant(0.95f);

    Vector3f edge_color0, edge_color1, edge_color2;
    edge_color0 = edge_color1 = edge_color2 = Vector3f::Constant(0.95f);

    if (rosy == 2) {
        edge_color0[0] *= 0.5f;
        edge_color1[2] *= 0.5f;
    }

    Float view_scale = transform_vector(Vector3f::UnitX()).norm();
    std::string envmap = "envmap_desat.exr";

    std::ofstream of("scene.xml");
    of << "<?xml version=\"1.0\"?>" << endl << endl
       << "<scene version=\"0.5.0\">" << endl
       << "\t<integrator type=\"path\">" << endl
       << "\t\t<boolean name=\"hideEmitters\" value=\"true\"/>" << endl
       << "\t</integrator>" << endl << endl;

    if (mLayers[InputMesh]->checked()) {
        of << "\t<shape type=\"ply\">" << endl
           << "\t\t<string name=\"filename\" value=\"scene_input.ply\"/>" << endl
           << "\t\t<transform name=\"toWorld\">" << endl
           << "\t\t\t<matrix value=\"" << mat_str(model) << "\"/>" << endl
           << "\t\t</transform>" << endl
           << "\t\t<bsdf type=\"roughplastic\">" << endl;
        if (mVisualizeBox->selectedIndex() == 1) {
            of << "\t\t\t<texture name=\"diffuseReflectance\" type=\"posyfield\">" << endl
               << "\t\t\t\t<integer name=\"posy\" value=\"" << posy << "\"/>" << endl
               << "\t\t\t\t<srgb name=\"interiorColor\" value=\"" << base_color.transpose() << "\"/>" << endl
               << "\t\t\t\t<srgb name=\"edgeColor0\" value=\"" << edge_color0.transpose() << "\"/>" << endl
               << "\t\t\t\t<srgb name=\"edgeColor1\" value=\"" << edge_color1.transpose() << "\"/>" << endl
               << "\t\t\t\t<srgb name=\"edgeColor2\" value=\"" << edge_color2.transpose() << "\"/>" << endl
               << "\t\t\t</texture>" << endl;
        } else if (mVisualizeBox->selectedIndex() == 2) {
            of << "\t\t\t<texture name=\"diffuseReflectance\" type=\"vertexcolors\"/>" << endl;
        } else if (mLayers[InputMeshWireframe]->checked()) {
            of << "\t\t\t<texture name=\"diffuseReflectance\" type=\"wireframe\">" << endl
               << "\t\t\t\t<float name=\"lineWidth\" value=\"" << mMeshStats.mAverageEdgeLength * view_scale / 20.f << "\"/>" << endl
               << "\t\t\t\t<srgb name=\"interiorColor\" value=\"" << base_color.transpose() << "\"/>" << endl
               << "\t\t\t\t<srgb name=\"edgeColor\" value=\"" << edge_color0.transpose() << "\"/>" << endl
               << "\t\t\t</texture>" << endl;
        } else {
            of << "\t\t\t<srgb name=\"diffuseReflectance\" value=\"" << base_color.transpose() << "\"/>" << endl;
        }
        of << "\t\t</bsdf>" << endl
           << "\t</shape>" << endl << endl;
    }

    if (mLayers[BrushStrokes]->checked()) {
        of << "\t<shape type=\"ply\">" << endl
           << "\t\t<string name=\"filename\" value=\"scene_brushstrokes.ply\"/>" << endl
           << "\t\t<transform name=\"toWorld\">" << endl
           << "\t\t\t<matrix value=\"" << mat_str(model) << "\"/>" << endl
           << "\t\t</transform>" << endl
           << "\t\t<bsdf type=\"roughplastic\">" << endl
           << "\t\t\t<texture name=\"diffuseReflectance\" type=\"vertexcolors\"/>" << endl
           << "\t\t</bsdf>" << endl
           << "\t</shape>" << endl << endl;
    }

    if (mLayers[FlowLines]->checked()) {
        bool dim = mLayers[FlowLines]->checked() && mLayers[BrushStrokes]->checked();
        of << "\t<shape type=\"ply\">" << endl
           << "\t\t<string name=\"filename\" value=\"scene_flowlines.ply\"/>" << endl
           << "\t\t<transform name=\"toWorld\">" << endl
           << "\t\t\t<matrix value=\"" << mat_str(model) << "\"/>" << endl
           << "\t\t</transform>" << endl;

        if (dim) {
           of << "\t\t<bsdf type=\"mask\">" << endl
              << "\t\t\t<spectrum name=\"opacity\" value=\"0.3\"/>" << endl
              << "\t\t\t<bsdf type=\"roughplastic\">" << endl
              << "\t\t\t\t<texture name=\"diffuseReflectance\" type=\"vertexcolors\"/>" << endl
              << "\t\t\t</bsdf>" << endl
              << "\t\t</bsdf>" << endl;
        } else {
           of << "\t\t<bsdf type=\"roughplastic\">" << endl
              << "\t\t\t<texture name=\"diffuseReflectance\" type=\"vertexcolors\"/>" << endl
              << "\t\t</bsdf>" << endl;
        }
        of << "\t</shape>" << endl << endl;
    }

    if (mLayers[OutputMesh]->checked() && mF_extracted.size() > 0) {
        envmap = "envmap.exr";
        of << "\t<shape type=\"ply\">" << endl
           << "\t\t<string name=\"filename\" value=\"scene_output.ply\"/>" << endl
           << "\t\t<transform name=\"toWorld\">" << endl
           << "\t\t\t<matrix value=\"" << mat_str(model) << "\"/>" << endl
           << "\t\t</transform>" << endl
           << "\t\t<bsdf type=\"force_twosided\">" << endl
           << "\t\t\t<bsdf type=\"roughplastic\">" << endl;
        if (mLayers[OutputMeshWireframe]->checked()) {
            Float lineWidth = mRes.scale() * view_scale / 20.f;
            if (posy == 3)
                lineWidth *= 2;
            of << "\t\t\t\t<texture name=\"diffuseReflectance\" type=\"wireframe\">" << endl
               << "\t\t\t\t\t<float name=\"lineWidth\" value=\"" << lineWidth << "\"/>" << endl
               << "\t\t\t\t\t<srgb name=\"interiorColor\" value=\"" << finalmesh_color.transpose() << "\"/>" << endl
               << "\t\t\t\t\t<srgb name=\"edgeColor\" value=\"0 0 0\"/>" << endl
               << "\t\t\t\t\t<boolean name=\"quads\" value=\"" << (posy == 4 ? "true" : "false") << "\"/>" << endl
               << "\t\t\t\t</texture>" << endl;
        } else {
            of << "\t\t\t\t<srgb name=\"diffuseReflectance\" value=\"" << finalmesh_color.transpose() << "\"/>" << endl;
        }
        of << "\t\t\t</bsdf>" << endl
           << "\t\t</bsdf>" << endl
           << "\t</shape>" << endl;
    }

    if (mLayers[OrientationFieldSingularities]->checked()) {
        Float radius = mRes.scale() * 0.4f * view_scale * 0.5f
         * std::pow((Float) 2, mOrientationFieldSingSizeSlider->value() * 4 - 2);

        of << "\t<bsdf type=\"roughplastic\" id=\"red\">" << endl
           << "\t\t<rgb name=\"diffuseReflectance\" value=\".8 0 0\"/>" << endl
           << "\t</bsdf>" << endl << endl
           << "\t<bsdf type=\"roughplastic\" id=\"green\">" << endl
           << "\t\t<rgb name=\"diffuseReflectance\" value=\"0 .8 0\"/>" << endl
           << "\t</bsdf>" << endl << endl
           << "\t<bsdf type=\"roughplastic\" id=\"blue\">" << endl
           << "\t\t<rgb name=\"diffuseReflectance\" value=\"0 0 .8\"/>" << endl
           << "\t</bsdf>" << endl << endl;

        for (auto &sing : mOrientationSingularities) {
            Vector3f p = transform_point(mRes.faceCenter(sing.first));

            std::string refname = "green";
            if (sing.second == 1)
                refname = "blue";
            else if (sing.second == (uint32_t) rosy-1)
                refname = "red";

            of << "\t<shape type=\"sphere\">" << endl
               << "\t\t<point name=\"center\" x=\"" << p.x() << "\" y=\"" << p.y()
               << "\" z=\"" << p.z() << "\"/>" << endl
               << "\t\t<float name=\"radius\" value=\"" << radius << "\"/>" << endl
               << "\t\t<ref id=\"" << refname << "\"/>" << endl
               << "\t</shape>" << endl << endl;
        }
    }

    if (mLayers[PositionFieldSingularities]->checked()) {
        Float radius = mRes.scale() * 0.4f * view_scale * 0.5f
         * std::pow((Float) 2, mPositionFieldSingSizeSlider->value() * 4 - 2);

        const Vector3f yellow(1.0f, 0.933f, 0.0f);
        const Vector3f orange(1.0f, 0.5f, 0.0f);

        int ctr = 0;
        for (auto &sing : mPositionSingularities) {
            Vector3f n = transform_vector(mRes.faceNormal(sing.first)).normalized();
            Vector3f p = transform_point(mRes.faceCenter(sing.first));

            int v = mRes.F()(0, sing.first);
            Vector3f q = transform_vector(mRes.Q().col(v));
            q = (q-n*n.dot(q)).normalized();

            auto shift = sing.second;
            auto rot = mOptimizer.posy() == 3 ? rotate60 : rotate90;
            Vector3f dir0, dir1;

            if (mOptimizer.posy() == 3) {
                Vector3f base = shift.x() * q + shift.y() * rot(q, n);
                dir0 = rot(base, -n);
                dir1 = rot(rot(base, -n), -n);
            } else {
                dir0 = rot(shift.x() * q, -n);
                dir1 = shift.y() * q;
            }
            of << "\t<shape type=\"sphere\" id=\"pos_sing_" << ctr++ << "\">" << endl
               << "\t\t<point name=\"center\" x=\"" << p.x() << "\" y=\"" << p.y()
               << "\" z=\"" << p.z() << "\"/>" << endl
               << "\t\t<float name=\"radius\" value=\"" << radius << "\"/>" << endl
               << "\t\t<bsdf type=\"roughplastic\">" << endl
               << "\t\t\t<texture type=\"posysing\" name=\"diffuseReflectance\">" << endl
               << "\t\t\t\t<point name=\"position\" x=\"" << p.x() << "\" y=\"" << p.y() << "\" z=\"" << p.z() << "\"/>" << endl
               << "\t\t\t\t<vector name=\"dir0\" x=\"" << dir0.x() << "\" y=\"" << dir0.y() << "\" z=\"" << dir0.z() << "\"/>" << endl
               << "\t\t\t\t<vector name=\"dir1\" x=\"" << dir1.x() << "\" y=\"" << dir1.y() << "\" z=\"" << dir1.z() << "\"/>" << endl
               << "\t\t\t\t<vector name=\"normal\" x=\"" << n.x() << "\" y=\"" << n.y() << "\" z=\"" << n.z() << "\"/>" << endl
               << "\t\t\t\t<srgb name=\"color\" value=\"" << ((shift.array().abs() <= 1).all() ? yellow : orange).transpose() << "\"/>" << endl
               << "\t\t\t</texture>" << endl
               << "\t\t</bsdf>" << endl
               << "\t</shape>" << endl << endl;
        }
    }

    of << "\t<emitter type=\"envmap\">" << endl
       << "\t\t<string name=\"filename\" value=\"" << envmap << "\"/>" << endl
       << "\t\t<float name=\"scale\" value=\"1.5\"/>" << endl
       << "\t\t<transform name=\"toWorld\">" << endl
       << "\t\t\t<rotate y=\"1\" angle=\"70\"/>" << endl
       << "\t\t\t<rotate x=\"1\" angle=\"-50\"/>" << endl
       << "\t\t</transform>" << endl
       << "\t</emitter>" << endl << endl
       << "\t<shape type=\"rectangle\" id=\"background\">" << endl
       << "\t\t<transform name=\"toWorld\">" << endl
       << "\t\t\t<matrix value=\"" << mat_str(model * mFloor.cast<float>()) << "\"/>" << endl
       << "\t\t</transform>" << endl
       << "\t\t<bsdf type=\"diffuse\">" << endl
       << "\t\t\t<spectrum name=\"reflectance\" value=\"0.7\"/>" << endl
       << "\t\t</bsdf>" << endl
       << "\t</shape>" << endl << endl
       << "\t<sensor type=\"perspective\">" << endl
       << "\t\t<float name=\"fov\" value=\"" << mCamera.viewAngle << "\"/>" << endl
       << "\t\t<float name=\"focusDistance\" value=\"" << focusDistance << "\"/>" << endl
       << "\t\t<string name=\"fovAxis\" value=\"y\"/>" << endl << endl
       << "\t\t<sampler type=\"halton\">" << endl
       << "\t\t\t<integer name=\"sampleCount\" value=\"256\"/>" << endl
       << "\t\t</sampler>" << endl
       << "\t\t<transform name=\"toWorld\">" << endl
       << "\t\t\t<scale x=\"-1\" z=\"-1\"/>" << endl
       << "\t\t\t<matrix value=\"" << mat_str(view.inverse()) << "\"/>" << endl
       << "\t\t</transform>" << endl
       << "\t\t<film type=\"ldrfilm\">" << endl
       << "\t\t\t<string name=\"pixelFormat\" value=\"rgb\"/>" << endl
       << "\t\t\t<string name=\"fileFormat\" value=\"jpeg\"/>" << endl
       << "\t\t\t<boolean name=\"banner\" value=\"false\"/>" << endl
       << "\t\t\t<integer name=\"width\" value=\"" << mSize.x() << "\"/>" << endl
       << "\t\t\t<integer name=\"height\" value=\"" << mSize.y() << "\"/>" << endl
       << "\t\t\t<rfilter type=\"mitchell\"/>" << endl
       << "\t\t</film>" << endl
       << "\t</sensor>" << endl
       << "</scene>" << endl;

#if !defined(_WIN32)
    pid_t pid = fork(); /* Create a child process */
    if (pid == -1) {
        throw std::runtime_error("Internal error!");
    } else if (pid == 0) {
        execlp("Mitsuba.app/Contents/MacOS/mtsgui", "Mitsuba.app/Contents/MacOS/mtsgui", "scene.xml", nullptr);
        execlp("bash", "bash", "-c", "source ~/projects/mitsuba-git/setpath.sh; mtsgui scene.xml", nullptr);
        exit(-1);
    }
#endif
}

void Viewer::extractConsensusGraph() {
    if (mRes.levels() == 0 || mRes.iterationsO() < 0)
        return;
    Float eps = mMeshStats.mAverageEdgeLength * (1.0f / 5.0f);

    int rosy = mOptimizer.rosy(), posy = mOptimizer.posy();
    Float scale = mRes.scale(), inv_scale = 1 / scale;
    auto compat_orientation = rosy == 2 ? compat_orientation_extrinsic_2 :
        (rosy == 4 ? compat_orientation_extrinsic_4 : compat_orientation_extrinsic_6);
    auto compat_position = posy == 4 ? compat_position_extrinsic_index_4 : compat_position_extrinsic_index_3;

    const MatrixXf &Q = mRes.Q(), &O = mRes.O(), &N = mRes.N(), &V = mRes.V();
    const AdjacencyMatrix &adj = mRes.adj();
    MatrixXf outputMeshWireframe;
    outputMeshWireframe.resize(6, 2*(adj[mRes.size()] - adj[0]));
    outputMeshWireframe.setZero();

    tbb::parallel_for(
        tbb::blocked_range<uint32_t>(0u, (uint32_t) V.cols(), GRAIN_SIZE),
        [&](const tbb::blocked_range<uint32_t> &range) {
            for (uint32_t i = range.begin(); i<range.end(); ++i) {
                for (Link *link = adj[i]; link != adj[i+1]; ++link) {
                    uint32_t j = link->id;
                    if (j <= i)
                        continue;

                    std::pair<Vector3f, Vector3f> Q_rot = compat_orientation(
                            Q.col(i), N.col(i), Q.col(j), N.col(j));

                    std::pair<Vector2i, Vector2i> shift = compat_position(
                            V.col(i), N.col(i), Q_rot.first, O.col(i),
                            V.col(j), N.col(j), Q_rot.second, O.col(j),
                            scale, inv_scale, nullptr);

                    Vector2i diff = shift.first-shift.second;
                    int diffSum = diff.cwiseAbs().sum();
                    Vector3f color;

                    if (diff.cwiseAbs() == Vector2i(1, 1)) {
                        if (posy == 4)
                            continue; /* Ignore diagonal lines for quads */
                        else
                            diffSum = 1;
                    }

                    if (diffSum == 0)
                        color = hex_color(0x22D3EE);
                    else if (diffSum == 1)
                        color = hex_color(0xA78BFA);
                    else
                        color = hex_color(0xE5E5E5);

                    outputMeshWireframe.col(2*(link-adj[0]))   << O.col(i) + N.col(i) * eps, color;
                    outputMeshWireframe.col(2*(link-adj[0])+1) << O.col(j) + N.col(j) * eps, color;
                }
            }
        }
    );

    mOutputMeshLines = outputMeshWireframe.cols();
    mOutputMeshWireframeShader.bind();
    mOutputMeshWireframeShader.uploadAttrib("position", MatrixXf(outputMeshWireframe.block(0, 0, 3, mOutputMeshLines)));
    mOutputMeshWireframeShader.uploadAttrib("color", MatrixXf(outputMeshWireframe.block(3, 0, 3, mOutputMeshLines)));
    mLayers[OutputMeshWireframe]->setChecked(true);
    repaint();
}

void Viewer::extractMesh() {
    if (mRes.levels() == 0 || mRes.iterationsO() < 0)
        return;
    int rosy = mOptimizer.rosy(), posy = mOptimizer.posy();
    repaint();

    Timer<> timer;
    std::vector<std::vector<TaggedLink>> adj_extracted;
    std::set<uint32_t> creaseOut;
    extract_graph(mRes, mExtrinsicBox->checked(), rosy, posy, adj_extracted,
                  mV_extracted, mN_extracted, mCreaseSet, creaseOut,
                  mDeterministic);

    Vector3f red = hex_color(0x111111);   /* output wireframe */

    int smooth_iterations = (int) std::round(mSmoothSlider->value() * 10);
    extract_faces(adj_extracted, mV_extracted, mN_extracted, mNf_extracted,
                  mF_extracted, posy, mRes.scale(), creaseOut, true,
                  mPureQuadBox->checked(), mBVH, smooth_iterations);

    /* Keep border (Outliner), as --keep-border */
    if (mKeepBorderBox && mKeepBorderBox->checked() && mRes.F().size() > 0) {
        if (mInputBorder.empty()) {
            cout << "Keep border: the input has no open border." << endl;
        } else {
            const BorderSnapStats s = snap_to_border(mInputBorder, mRes.scale(), mF_extracted, mV_extracted,
                                                     mNf_extracted);
            cout << "Keep border: " << s.snapped << " of " << s.borderVertices
                 << " border vertices snapped onto the input border, " << s.inserted << " input corners added";
            if (s.tooFar > 0)
                cout << ", " << s.tooFar << " too far from it, left in place";
            cout << "." << endl;
        }
    }

    cout << "Extraction is done. (total time: " << timeString(timer.value()) << ")" << endl;
    mUVExtracted.resize(2, 0);
    uploadOutputMesh();
}

/* The output mesh (mF_extracted, mV_extracted, mNf_extracted) to the GPU,
   then shown with its wireframe */
void Viewer::uploadOutputMesh() {
    const int posy = (int) mF_extracted.rows();
    Vector3f red = hex_color(0x111111);   /* output wireframe */
    int fmult = posy == 3 ? 1 : 2;

    MatrixXu F_gpu(3, mF_extracted.cols()*fmult);
    MatrixXf N_gpu(3, mF_extracted.cols()*posy);
    MatrixXf O_gpu(3, mF_extracted.cols()*posy);
    MatrixXf outputMeshWireframe(6, mF_extracted.cols() * posy * 2);

    for (uint32_t i=0; i<(uint32_t) mF_extracted.cols(); ++i) {
        int base = posy*i;
        F_gpu.col(fmult*i) = Vector3u(base+0, base+1, base+2);
        if (posy == 4)
            F_gpu.col(fmult*i+1) = Vector3u(base+2, base+3, base+0);
        bool irregular = posy == 4 && mF_extracted(2, i) == mF_extracted(3, i);
        for (int j=0; j<posy; ++j) {
            uint32_t k = mF_extracted(j, i), kn = mF_extracted((j+1)%posy, i);

            Vector3f col = red;
            if (irregular && j >= 1)
                col = Vector3f::Zero();
            outputMeshWireframe.col(i*2*posy + j*2 + 0) << mV_extracted.col(k), col;
            outputMeshWireframe.col(i*2*posy + j*2 + 1) << mV_extracted.col(kn), col;
            O_gpu.col(i*posy + j) = mV_extracted.col(k);
            N_gpu.col(i*posy + j) = mNf_extracted.col(i);
        }
    }

    /* UV checker: the output's UVs per corner (an irregular column, an
       edge (a, b) of a larger polygon, takes the UVs of a and b, and their
       mean over the polygon at its centre) */
    if (mOutputUVBox && mOutputUVBox->checked() && mUVExtracted.cols() != mF_extracted.size())
        computeOutputUVs();
    MatrixXf T_gpu = MatrixXf::Zero(2, mF_extracted.cols() * posy);
    if (mUVExtracted.cols() == mF_extracted.size()) {
        std::map<std::pair<uint32_t, uint32_t>, Vector2f> cornerUV;   /* (centre, vertex) */
        std::map<uint32_t, std::pair<Vector2f, int>> centreUV;
        for (uint32_t i = 0; i < (uint32_t) mF_extracted.cols(); ++i)
            if (posy == 4 && mF_extracted(2, i) == mF_extracted(3, i) && mF_extracted(1, i) != mF_extracted(2, i)) {
                const Vector2f uv = mUVExtracted.col(i * posy);
                cornerUV[std::make_pair(mF_extracted(2, i), mF_extracted(0, i))] = uv;
                auto &c = centreUV[mF_extracted(2, i)];
                c.first += uv;
                c.second += 1;
            }
        for (uint32_t i = 0; i < (uint32_t) mF_extracted.cols(); ++i) {
            const bool irregular = posy == 4 && mF_extracted(2, i) == mF_extracted(3, i) &&
                                   mF_extracted(1, i) != mF_extracted(2, i) && centreUV.count(mF_extracted(2, i));
            for (int j = 0; j < posy; ++j) {
                Vector2f uv = mUVExtracted.col(i * posy + j);
                if (irregular && j == 1) {
                    auto it = cornerUV.find(std::make_pair(mF_extracted(2, i), mF_extracted(1, i)));
                    if (it != cornerUV.end())
                        uv = it->second;
                } else if (irregular && j >= 2) {
                    const auto &c = centreUV[mF_extracted(2, i)];
                    uv = c.first / (Float) c.second;
                }
                T_gpu.col(i * posy + j) = uv;
            }
        }
    }

    mOutputMeshShader.bind();
    mOutputMeshShader.uploadAttrib("position", O_gpu);
    mOutputMeshShader.uploadAttrib("normal", N_gpu);
    mOutputMeshShader.uploadAttrib("texcoord", T_gpu);
    mOutputMeshShader.uploadIndices(F_gpu);
    mOutputMeshFaces = F_gpu.cols();
    mOutputMeshLines = outputMeshWireframe.cols();
    mOutputMeshWireframeShader.bind();
    mOutputMeshWireframeShader.uploadAttrib("position", MatrixXf(outputMeshWireframe.block(0, 0, 3, mOutputMeshLines)));
    mOutputMeshWireframeShader.uploadAttrib("color", MatrixXf(outputMeshWireframe.block(3, 0, 3, mOutputMeshLines)));

    while (!(mLayers[OutputMesh]->checked() && mLayers[OutputMeshWireframe]->checked()))
        keyboardEvent(GLFW_KEY_BACKSLASH, 0, true, 0);
    refreshOutliner();   /* Use viewport result is now possible */
}

void Viewer::traceFlowLines() {
    if (toolActive() && !mScreenCurve.empty())
        return;
    bool pointcloud = mRes.F().size() == 0;
    int version = mRes.iterationsQ();
    if (mRes.levels() == 0 || !mBVH || version < 0 || pointcloud)
        return;
    int rosy = mOptimizer.rosy(), posy = mOptimizer.posy();

    const MatrixXf &V = mRes.V(), &N = mRes.N(), &Q = mRes.Q();
    const MatrixXu &F = mRes.F();

    auto rotate = rosy == 2 ? rotate180 : (rosy == 4 ? rotate90 : rotate60);

    Float scale = std::pow((Float) 2, mFlowLineSlider->value() * 4 - 2);
    Float edgeLength = mMeshStats.mAverageEdgeLength*2;

    const Float targetLength = edgeLength * 20;
    const Float stepSize  = edgeLength / 2.0f;
    const Float thickness = edgeLength / 3.0f;

    const Float eps = pointcloud ? edgeLength : (edgeLength / 10);
    const uint32_t nSteps = (uint32_t) (targetLength / stepSize);
    uint32_t nLines = mMeshStats.mSurfaceArea / (edgeLength * thickness) * 0.02f * scale;
    if (posy == 3)
        nLines *= 2;
    const uint32_t meshSize = pointcloud ? mRes.V().size() : mRes.F().size();
    const size_t nTriangles = nLines*nSteps*2;
    const size_t nVertices = nLines*(nSteps+1)*2;

    MatrixXu indices(3, nTriangles);
    MatrixXf position(3, nVertices);
    MatrixXu8 color(4, nVertices);
    std::vector<tbb::spin_mutex> locks(meshSize * (rosy/2));
    indices.setZero();
    cout << "Tracing " << nLines << " flow lines ..";
    cout.flush();
    Timer<> timer;

    tbb::parallel_for(
        tbb::blocked_range<uint32_t>(0u, (uint32_t) nLines, GRAIN_SIZE),
        [&](const tbb::blocked_range<uint32_t> &range) {
            std::set<uint32_t> locked;
            pcg32 rng;
            for (uint32_t k = range.begin(); k != range.end(); ++k) {
                rng.seed(1, k);
                Vector4u8 cvalue;
                rng.nextFloat();   /* keeps the random sequence, hence the line placement */
                int nTries = 0;
                Float height = rng.nextFloat() * eps + eps;

                do {
                    size_t vertexIdx = k * 2 * (nSteps+1);
                    size_t triangleIdx = k*nSteps*2;
                    uint32_t startIdx = rng.nextUInt(V.cols());

                    Vector3f p = V.col(startIdx), n = N.col(startIdx), q = Q.col(startIdx);
                    const uint32_t nrot = rng.nextUInt(rosy);
                    for (uint32_t i = 0; i < nrot; ++i)
                        q = rotate(q, n);
                    cvalue = flow_line_color(mFlowColorMode, k, nrot, rosy);

                    Vector3f t = n.cross(q);

                    position.col(vertexIdx) = p + n*height;
                    color.col(vertexIdx++) = cvalue;
                    position.col(vertexIdx) = p + n*height;
                    color.col(vertexIdx++) = cvalue;

                    bool fail = false;
                    locked.clear();
                    for (uint32_t step=0; step<nSteps; ++step) {
                        p += q * stepSize;
                        Vector3f o = p;
                        if (pointcloud)
                            o += n * eps;
                        Ray ray1(o,  n, 0, edgeLength * 2);
                        Ray ray2(o, -n, 0, edgeLength * 2);
                        uint32_t idx1 = 0, idx2 = 0;
                        Float t1 = 0, t2 = 0;
                        Vector2f uv1, uv2;
                        bool hit1 = mBVH->rayIntersect(ray1, idx1, t1, &uv1);
                        bool hit2 = mBVH->rayIntersect(ray2, idx2, t2, &uv2);
                        if (!hit1 && !hit2) {
                            fail = true;
                            break;
                        }
                        if (t2 < t1) {
                            p = ray2(t2);
                            uv1 = uv2;
                            t1 = t2;
                            idx1 = idx2;
                        } else {
                            p = ray1(t1);
                        }

                        Vector3f qp;
                        if (pointcloud) {
                            n = N.col(idx1);
                            qp  = Q.col(idx1);
                        } else {
                            n = ((1 - uv1.sum()) * N.col(F(0, idx1)) + uv1.x() * N.col(F(1, idx1)) + uv1.y() * N.col(F(2, idx1))).normalized();
                            qp  = Q.col(F(0, idx1));
                        }
                        q = (q-n.dot(q)*n).normalized();
                        qp = (qp-n.dot(qp)*n).normalized();

                        Vector3f best = Vector3f::Zero();
                        Float best_dp = -std::numeric_limits<Float>::infinity();
                        int best_index = -1;
                        for (int j=0; j<rosy; ++j) {
                            Float dp = qp.dot(q);
                            if (dp > best_dp) {
                                best_dp = dp;
                                best = qp;
                                best_index = j;
                            }
                            qp = rotate(qp, n);
                        }

                        uint32_t lock_idx = idx1*(rosy/2) + best_index%(rosy/2);
                        if (locked.find(lock_idx) == locked.end()) {
                            if (!locks[lock_idx].try_lock()) {
                                fail = true;
                                break;
                            }
                            locked.insert(lock_idx);
                        }

                        q = (best-n.dot(best)*n).normalized();
                        t = n.cross(q);
                        indices.col(triangleIdx++) << vertexIdx, vertexIdx-2, vertexIdx-1;
                        indices.col(triangleIdx++) << vertexIdx, vertexIdx-1, vertexIdx+1;

                        Float thicknessP = (1-std::pow((2*((step+1) / (Float) nSteps)-1), 2.0f)) * thickness;
                        position.col(vertexIdx) = p + t * thicknessP + n*height;
                        color.col(vertexIdx++) = cvalue;
                        position.col(vertexIdx) = p - t * thicknessP + n*height;
                        color.col(vertexIdx++) = cvalue;
                    }
                    if (fail) {
                        for (auto l : locked)
                            locks[l].unlock();
                        if (++nTries > 10) {
                            indices.block(0, k*nSteps*2, 3, nSteps*2).setConstant(0);
                            break;
                        }
                        continue;
                    } else {
                        break;
                    }
                } while (true);
            }
        }
    );

    cout << "done. (took " << timeString(timer.value()) << ")" << endl;
    mFlowLineShader.bind();
    mFlowLineShader.uploadAttrib("position", position, version);
    mFlowLineShader.uploadAttrib("color", color, version);
    mFlowLineShader.uploadIndices(indices);
    mFlowLineFaces = nTriangles;
    repaint();
}

void Viewer::resetState() {
    {
        std::lock_guard<ordered_lock> lock(mRes.mutex());
        mOptimizer.stop();
    }
    bool hasData = mRes.levels() > 0 && mRes.size() > 0;
    bool pointcloud = hasData && mRes.F().size() == 0;
    mOutputMeshFaces = 0;
    mOutputMeshLines = 0;
    mFlowLineFaces = 0;
    mStrokeFaces = 0;
    mContinueWithPositions = false;
    if (mStrokes.size() > 0)
        mRes.clearConstraints();
    mStrokes.clear();
    mCamera.arcball = Arcball();
    mCamera.arcball.setSize(mSize);
    mCamera.zoom = 1.0f;
    mCamera.modelTranslation = -mMeshStats.mWeightedCenter.cast<float>();
    for (int i=0; i<12; ++i)
        mCameraSnapshots[i] = mCamera;
    mDrawIndex = 0;
    mNeedsRepaint = true;
    mTranslate = mDrag = false;
    mFloor.setZero();
    mLayers[InputMesh]->setCaption(pointcloud ? "Input point cloud" : "Input mesh");
    mLayers[InputMesh]->setChecked(hasData);
    mLayers[InputMesh]->setEnabled(hasData);
    mLayers[InputMeshWireframe]->setEnabled(hasData);
    mLayers[InputMeshWireframe]->setChecked(false);
    mLayers[InputMeshWireframe]->setEnabled(mRes.F().size() > 0);
    mLayers[VertexLabels]->setChecked(false);
    mLayers[VertexLabels]->setEnabled(hasData);
    mLayers[FaceLabels]->setChecked(false);
    mLayers[FaceLabels]->setEnabled(hasData);
    mLayers[FlowLines]->setChecked(false);
    mLayers[FlowLines]->setEnabled(hasData);
    mLayers[OrientationField]->setChecked(false);
    mLayers[OrientationField]->setEnabled(hasData);
    mLayers[PositionField]->setChecked(false);
    mLayers[PositionField]->setEnabled(hasData);
    mLayers[OrientationFieldSingularities]->setChecked(false);
    mLayers[OrientationFieldSingularities]->setEnabled(hasData && !pointcloud);
    mLayers[PositionFieldSingularities]->setChecked(false);
    mLayers[PositionFieldSingularities]->setEnabled(hasData && !pointcloud);
    mLayers[OutputMeshWireframe]->setChecked(false);
    mLayers[OutputMeshWireframe]->setEnabled(hasData);
    mLayers[OutputMesh]->setChecked(false);
    mLayers[OutputMesh]->setEnabled(hasData);
    mLayers[BrushStrokes]->setChecked(false);
    mLayers[BrushStrokes]->setEnabled(hasData);
    mVisualizeBox->setSelectedIndex(0);
    mTargetBox->setEnabled(hasData);
    mTargetSlider->setEnabled(hasData);
    for (int i = 0; i < 2; ++i)
        mTargetModeBtn[i]->setEnabled(hasData);
    mOrientationFieldSizeSlider->setEnabled(mLayers[OrientationField]->checked());
    mOrientationFieldSizeSlider->setValue(0.5f);
    mFlowLineSlider->setEnabled(mLayers[FlowLines]->checked());
    mFlowLineSlider->setValue(0.5f);
    mOrientationFieldSingSizeSlider->setEnabled(mLayers[OrientationFieldSingularities]->checked());
    mOrientationFieldSingSizeSlider->setValue(0.5f);
    mPositionFieldSingSizeSlider->setEnabled(mLayers[PositionFieldSingularities]->checked());
    mPositionFieldSingSizeSlider->setValue(0.5f);
    mHierarchyLevelBox->setEnabled(hasData);
    mHierarchyPlusButton->setEnabled(hasData);
    mHierarchyMinusButton->setEnabled(hasData);
    mVisualizeBox->setEnabled(hasData);

    /* Orientation field */
    mSolveOrientationBtn->setPushed(false);
    mSolveOrientationBtn->setEnabled(hasData);
    mOrientationComb->setPushed(false);
    mOrientationComb->setEnabled(hasData && !pointcloud);
    mOrientationAttractor->setEnabled(false);
    mOrientationAttractor->setPushed(false);
    mOrientationScareBrush->setEnabled(false);
    mOrientationScareBrush->setPushed(false);

    /* Position field */
    mSolvePositionBtn->setEnabled(false);
    mSolvePositionBtn->setPushed(false);
    mPositionAttractor->setEnabled(false);
    mPositionAttractor->setPushed(false);
    mPositionScareBrush->setEnabled(false);
    mPositionScareBrush->setPushed(false);
    mEdgeBrush->setEnabled(hasData && !pointcloud);
    mEdgeBrush->setPushed(false);

    mExportBtn->setEnabled(false);

    mExtrinsicBox->setChecked(true);
    mOptimizer.setExtrinsic(true);
    mSymmetryBox->setEnabled(hasData);
    setSymmetry(4, 4);
    mOrientationSingularities.clear();
    mPositionSingularities.clear();
    mSelectedLevel = -1;
    if (hasData)
        setTargetVertexCount(mRes.V().cols() / 16);
    setLevel(-1);
    refreshColors();
    mOrientationSingularityBox->setValue("0");
    mPositionSingularityBox->setValue("0");
    mOrientationSingularityBox->setEnabled(!pointcloud && hasData);
    mPositionSingularityBox->setEnabled(!pointcloud && hasData);
    mSaveBtn->setEnabled(false);
    mSwitchBtn->setEnabled(false);
    /* the default of the command line (-S 2): the viewport, the Outliner
       and the copied command line give the same meshes */
    mSmoothSlider->setValue(2.0f/10.f);
    mSmoothSlider->callback()(mSmoothSlider->value());

    mCreaseBox->setChecked(mCreaseAngle >= 0);
    mCreaseBox->setEnabled(hasData && !pointcloud);
    mExtrinsicBox->setEnabled(hasData);
    mAlignToBoundariesBox->setEnabled(hasData && !pointcloud);
    mAlignToBoundariesBox->setChecked(false);
    mCreaseAngleSlider->setEnabled(hasData && mCreaseAngle >= 0);
    mCreaseAngleBox->setEnabled(hasData && mCreaseAngle >= 0);

    if (mCreaseAngle >= 0) {
        mCreaseAngleSlider->setValue(mCreaseAngle / 90.0f);
        mCreaseAngleBox->setValue(std::to_string((int) mCreaseAngle));
        mCreaseAngleBox->setUnits(utf8(0x00B0).data());
    } else {
        mCreaseAngleSlider->setValue(0.0f);
        mCreaseAngleBox->setValue(utf8(0x00D8).data());
        mCreaseAngleBox->setUnits("");
    }
}

void Viewer::refreshColors() {
    if (mRes.levels() == 0)
        return;

    uint32_t n = mRes.V().cols(), extra = (uint32_t) mCreaseMap.size();
    MatrixXu8 C(4, n + extra);
    Vector4u8 red(255, 76, 76, 255);
    C.setZero();
    int level = mSelectedLevel;

    switch (mVisualizeBox->selectedIndex()) {
        case 0:
        case 1:
            break;
        case 2: /* Hierarchy */
            if (level >= 0) {
                const std::vector<std::vector<uint32_t>> &phases = mRes.phases(level);
                MatrixXu8 Cp(4, mRes.size(level));

                Float hue = 0.0f;
                for (auto phase : phases) {
                    hue = std::fmod(hue + 0.61803398f, 1.f);
                    Vector4u8 color;
                    pcg32 rng;
                    for (uint32_t i : phase) {
                        color << (hsv_to_rgb(hue, 0.5f, 0.5f * rng.nextFloat() + 0.5f) * 255).cast<uint8_t>(), (uint8_t) 255;
                        Cp.col(i) = color;
                    }
                }

                for (int i=level-1; i>=0; --i) {
                    MatrixXu8 Cp2(4, mRes.size(i));
                    const MatrixXu &toUpper = mRes.toUpper(i);
                    for (size_t j=0; j < (size_t) Cp.cols(); ++j) {
                        for (int k=0; k<2; ++k) {
                            uint32_t dest = toUpper(k, j);
                            if (dest != INVALID)
                                Cp2.col(dest) = Cp.col(j);
                        }
                    }
                    Cp = std::move(Cp2);
                }
                C.topLeftCorner(4, n) = Cp;
            }

            break;
        case 3: /* Creases */
            for (auto c : mCreaseSet)
                C.col(c) = red;
            break;
        case 4: /* Boundaries */
            C.topLeftCorner(4, n) = red * mBoundaryVertices.cast<uint8_t>().transpose();
            break;
        case 5: /* Non-manifold vertices */
            C.topLeftCorner(4, n) = red * mNonmanifoldVertices.cast<uint8_t>().transpose();
            break;
        case 6: {/* Curl */
                //VectorXf curl;
                //compute_curl(mRes, curl);
                //jet(curl, C);
            }

            break;
    }
    for (auto &c : mCreaseMap)
        C.col(c.first) = C.col(c.second);
    mMeshShader44.bind();
    mMeshShader44.uploadAttrib("color", C);
    repaint();
}

void Viewer::saveState(std::string filename) {
    if (filename.empty()) {
        filename = fileDialog({{"ply", "Stanford PLY"}}, true);

        if (filename == "")
            return;
    }
    std::lock_guard<ordered_lock> lock(mRes.mutex());

    try {
        GUISerializer state;
        state.set("gui", this);
        state.set("gui.size", mSize);

        /* Camera configuration */
        state.pushPrefix("camera");
        state.set("arcball", mCamera.arcball.state());
        state.set("zoom", mCamera.zoom);
        state.set("modelZoom", mCamera.modelZoom);
        state.set("modelTranslation", mCamera.modelTranslation);
        state.set("viewAngle", mCamera.viewAngle);
        state.popPrefix();

        for (int i=0; i<12; ++i) {
            state.pushPrefix("camera." + std::to_string(i));
            state.set("arcball", mCameraSnapshots[i].arcball.state());
            state.set("zoom", mCameraSnapshots[i].zoom);
            state.set("modelZoom", mCameraSnapshots[i].modelZoom);
            state.set("modelTranslation", mCameraSnapshots[i].modelTranslation);
            state.set("viewAngle", mCameraSnapshots[i].viewAngle);
            state.popPrefix();
        }

        state.pushPrefix("meshStats");
        state.set("weightedCenter", mMeshStats.mWeightedCenter);
        state.set("averageEdgeLength", mMeshStats.mAverageEdgeLength);
        state.set("surfaceArea", mMeshStats.mSurfaceArea);
        state.set("aabb.min", mMeshStats.mAABB.min);
        state.set("aabb.max", mMeshStats.mAABB.max);
        state.popPrefix();

        state.pushPrefix("data");
        state.set("nonmanifoldVertices", mNonmanifoldVertices);
        state.set("boundaryVertices", mBoundaryVertices);
        state.set("creaseAngle", mCreaseAngle);
        state.set("outputMeshFaces", mOutputMeshFaces);
        state.set("outputMeshLines", mOutputMeshLines);
        state.set("flowLineFaces", mFlowLineFaces);
        state.set("strokeFaces", mStrokeFaces);
        state.set("selectedLevel", mSelectedLevel);
        state.set("creaseMap", mCreaseMap);
        state.set("creaseSet", mCreaseSet);
        state.set("orientationSingularities", mOrientationSingularities);
        state.set("positionSingularities", mPositionSingularities);
        state.set("filename", mFilename);
        state.set("deterministic", mDeterministic);
        state.set("floor", MatrixXf(mFloor));

        state.set("strokeCount", (uint32_t) mStrokes.size());
        for (uint32_t i = 0; i<mStrokes.size(); ++i) {
            state.pushPrefix("stroke." + std::to_string(i));
            state.set("type", mStrokes[i].first);
            auto const &stroke = mStrokes[i].second;
            MatrixXf p(3, stroke.size()), n(3, stroke.size());
            VectorXu f(stroke.size());
            for (uint32_t j=0; j<stroke.size(); ++j) {
                p.col(j) = stroke[j].p;
                n.col(j) = stroke[j].n;
                f[j] = stroke[j].f;
            }
            state.set("p", p);
            state.set("n", n);
            state.set("f", f);
            state.popPrefix();
        }

        state.popPrefix();

        state.pushPrefix("extracted");
        state.set("F", mF_extracted);
        state.set("V", mV_extracted);
        state.set("N", mN_extracted);
        state.set("Nf", mNf_extracted);
        state.popPrefix();

        state.pushPrefix("optimizer");
        mOptimizer.save(state);
        state.popPrefix();

        state.pushPrefix("mres");
        mRes.save(state);
        state.popPrefix();

        state.pushPrefix("gpu");
        mMeshShader44.save(state);
        mOutputMeshShader.save(state);
        mOutputMeshWireframeShader.save(state);
        mFlowLineShader.save(state);
        mStrokeShader.save(state);
        mPositionSingularityShader.save(state);
        mOrientationSingularityShader.save(state);
        state.popPrefix();

        //cout << "Writing " << state << endl;
        mOperationStart = mLastProgressMessage = glfwGetTime();
        mProcessEvents = false;
        glfwMakeContextCurrent(nullptr);
        state.write(filename, mProgress);
        mTranslate = mDrag = false;
        mTranslateStart = Vector2i::Constant(-1);
        mProgressWindow->setVisible(false);
        mProcessEvents = true;
        glfwMakeContextCurrent(mGLFWWindow);
    } catch (...) {
        mProgressWindow->setVisible(false);
        mProcessEvents = true;
        glfwMakeContextCurrent(mGLFWWindow);
        throw;
    }
}

void Viewer::loadState(std::string filename, bool compat) {
    if (filename.empty()) {
        filename = fileDialog({{"ply", "Stanford PLY"}}, false);
        if (filename == "")
            return;
    }
    std::lock_guard<ordered_lock> lock(mRes.mutex());
    try {
        mOperationStart = mLastProgressMessage = glfwGetTime();
        mProcessEvents = false;
        glfwMakeContextCurrent(nullptr);
        GUISerializer state(filename, compat, mProgress);
        mProgressWindow->setVisible(false);
        mProcessEvents = true;
        glfwMakeContextCurrent(mGLFWWindow);
        //cout << state << endl;

        /* Gui settings */
        state.get("gui", this);
        state.get("gui.size", mSize);
        performLayout(mNVGContext);

        /* Camera configuration */
        state.pushPrefix("camera");
        state.get("arcball", mCamera.arcball.state());
        state.get("zoom", mCamera.zoom);
        state.get("modelZoom", mCamera.modelZoom);
        state.get("modelTranslation", mCamera.modelTranslation);
        state.get("viewAngle", mCamera.viewAngle);
        state.popPrefix();

        for (int i=0; i<12; ++i) {
            state.pushPrefix("camera." + std::to_string(i));
            state.get("arcball", mCameraSnapshots[i].arcball.state());
            state.get("zoom", mCameraSnapshots[i].zoom);
            state.get("modelZoom", mCameraSnapshots[i].modelZoom);
            state.get("modelTranslation", mCameraSnapshots[i].modelTranslation);
            state.get("viewAngle", mCameraSnapshots[i].viewAngle);
            state.popPrefix();
        }

        state.pushPrefix("meshStats");
        state.get("weightedCenter", mMeshStats.mWeightedCenter);
        state.get("averageEdgeLength", mMeshStats.mAverageEdgeLength);
        state.get("surfaceArea", mMeshStats.mSurfaceArea);
        state.get("aabb.min", mMeshStats.mAABB.min);
        state.get("aabb.max", mMeshStats.mAABB.max);
        state.popPrefix();

        state.pushPrefix("data");
        state.get("nonmanifoldVertices", mNonmanifoldVertices);
        state.get("boundaryVertices", mBoundaryVertices);
        state.get("creaseAngle", mCreaseAngle);
        state.get("outputMeshFaces", mOutputMeshFaces);
        state.get("outputMeshLines", mOutputMeshLines);
        state.get("flowLineFaces", mFlowLineFaces);
        state.get("strokeFaces", mStrokeFaces);
        state.get("selectedLevel", mSelectedLevel);
        state.get("creaseMap", mCreaseMap);
        state.get("creaseSet", mCreaseSet);
        state.get("orientationSingularities", mOrientationSingularities);
        state.get("positionSingularities", mPositionSingularities);
        state.get("filename", mFilename);
        state.get("deterministic", mDeterministic);
        MatrixXf floor;
        state.get("floor", floor);
        mFloor = floor;

        uint32_t strokeCount;
        state.get("strokeCount", strokeCount);
        mStrokes.resize(strokeCount);
        for (uint32_t i = 0; i<strokeCount; ++i) {
            auto &stroke = mStrokes[i].second;
            state.pushPrefix("stroke." + std::to_string(i));

            state.get("type", mStrokes[i].first);

            MatrixXf p, n;
            VectorXu f;
            state.get("p", p);
            state.get("n", n);
            state.get("f", f);

            stroke.resize(p.cols());
            for (uint32_t j=0; j<stroke.size(); ++j) {
                stroke[j].p = p.col(j);
                stroke[j].n = n.col(j);
                stroke[j].f = f[j];
            }
            state.popPrefix();
        }

        state.popPrefix();

        state.pushPrefix("extracted");
        state.get("F", mF_extracted);
        state.get("V", mV_extracted);
        state.get("N", mN_extracted);
        state.get("Nf", mNf_extracted);
        state.popPrefix();

        state.pushPrefix("optimizer");
        mOptimizer.load(state);
        state.popPrefix();

        state.pushPrefix("gpu");
        mMeshShader44.load(state);
        mOutputMeshShader.load(state);
        mOutputMeshWireframeShader.load(state);
        mFlowLineShader.load(state);
        mStrokeShader.load(state);
        mPositionSingularityShader.load(state);
        mOrientationSingularityShader.load(state);
        state.popPrefix();

        if (mBVH) {
            delete mBVH;
            mBVH = NULL;
        }
        mRes.free();
        state.pushPrefix("mres");
        mRes.load(state);
        state.popPrefix();
        if (mRes.levels() > 0 && mRes.size() > 0) {
            mBVH = new BVH(&mRes.F(), &mRes.V(), &mRes.N(), mMeshStats.mAABB);
            mBVH->build();
            mRes.printStatistics();
            mBVH->printStatistics();
        }

        shareGLBuffers();
        repaint();
        glfwSetWindowSize(mGLFWWindow, mSize.x(), mSize.y());
    } catch (...) {
        mProgressWindow->setVisible(false);
        mProcessEvents = true;
        glfwMakeContextCurrent(mGLFWWindow);
        throw;
    }
}

void Viewer::computeCameraMatrices(Eigen::Matrix4f &model,
                                   Eigen::Matrix4f &view,
                                   Eigen::Matrix4f &proj) {
    view = lookAt(mCamera.eye, mCamera.center, mCamera.up);

    float fH = std::tan(mCamera.viewAngle / 360.0f * M_PI) * mCamera.dnear;
    float fW = fH * (float) mSize.x() / (float) mSize.y();

    proj = frustum(-fW, fW, -fH, fH, mCamera.dnear, mCamera.dfar);
    model = mCamera.arcball.matrix();

    model = scale(model, Eigen::Vector3f::Constant(mCamera.zoom * mCamera.modelZoom));
    model = translate(model, mCamera.modelTranslation);
}

std::pair<Vector3f, Vector3f> Viewer::singularityPositionAndNormal(uint32_t f) const {
    const MatrixXu &F = mRes.F();
    const MatrixXf &N = mRes.N(), &V = mRes.V();

    uint32_t i0 = F(0, f), i1 = F(1, f), i2 = F(2, f);
    Vector3f v0 = V.col(i0), v1 = V.col(i1), v2 = V.col(i2);
    Vector3f n0 = N.col(i0), n1 = N.col(i1), n2 = N.col(i2);
    uint32_t k = 0;
    Vector3f n = Vector3f::Zero(), p = Vector3f::Zero();

    if (mCreaseSet.find(i0) != mCreaseSet.end()) { p += v0; n += n0; k++; }
    if (mCreaseSet.find(i1) != mCreaseSet.end()) { p += v1; n += n1; k++; }
    if (mCreaseSet.find(i2) != mCreaseSet.end()) { p += v2; n += n2; k++; }

    if (k == 0) {
        p += v0 + v1 + v2;
        n += n0 + n1 + n2;
        k = 3;
    }

    return std::make_pair(p/k, n.normalized());
}

bool Viewer::refreshOrientationSingularities() {
    if (mRes.iterationsQ() == mOrientationSingularityShader.attribVersion("position") || mRes.iterationsQ() < 0)
        return false;

    compute_orientation_singularities(mRes, mOrientationSingularities,
            mExtrinsicBox->checked(), mOptimizer.rosy());

    uint32_t n = mOrientationSingularities.size();

    MatrixXf position(3, n), color(3, n), normal(3, n), dir(3, n);
    dir.setZero();

    const Vector3f red   = hex_color(0xF87171),    /* valence 5 */
                   green = hex_color(0x4ADE80),    /* other indices (6-RoSy) */
                   blue  = hex_color(0x60A5FA);    /* valence 3 */

    uint32_t ctr = 0;
    const Float eps = mMeshStats.mAverageEdgeLength * 1.0f / 5.0f;
    for (auto &sing : mOrientationSingularities) {
        auto data = singularityPositionAndNormal(sing.first);
        position.col(ctr) = data.first + data.second * eps;
        normal.col(ctr) = data.second;

        Vector3f c;
        if (sing.second == 1)
            c = blue;
        else if (sing.second == (uint32_t) mOptimizer.rosy() - 1u)
            c = red;
        else
            c = green;

        color.col(ctr) = c;
        ctr++;
    }

    int version = mRes.iterationsQ();
    mOrientationSingularityShader.bind();
    mOrientationSingularityShader.uploadAttrib("position", position, version);
    mOrientationSingularityShader.uploadAttrib("color", color, version);
    mOrientationSingularityShader.uploadAttrib("normal", normal, version);
    mOrientationSingularityShader.uploadAttrib("dir1", dir, version);
    mOrientationSingularityShader.shareAttrib(mOrientationSingularityShader, "dir1", "dir2");

    mOrientationSingularityBox->setValue(std::to_string(n));
    return true;
}

bool Viewer::refreshPositionSingularities() {
    if (mRes.iterationsO() == mPositionSingularityShader.attribVersion("position") || mRes.iterationsO() < 0)
        return false;

    compute_position_singularities(mRes, mOrientationSingularities, mPositionSingularities,
        mExtrinsicBox->checked(), mOptimizer.rosy(), mOptimizer.posy());

    uint32_t size = mPositionSingularities.size();
    MatrixXf position(3, size), color(3, size), normal(3, size), dir1(3, size), dir2(3, size);
    dir1.setZero();
    dir2.setZero();

    const Vector3f yellow = hex_color(0xFACC15);
    const Vector3f orange = hex_color(0xF472B6);   /* pink: orange is reserved for your strokes */

    uint32_t ctr = 0;
    const Float eps = mMeshStats.mAverageEdgeLength * 1.0f / 5.0f;
    for (auto &sing : mPositionSingularities) {
        auto data = singularityPositionAndNormal(sing.first);
        position.col(ctr) = data.first + data.second * eps;
        normal.col(ctr) = data.second;

        int v = mRes.F()(0, sing.first);
        Vector3f q = mRes.Q().col(v);
        Vector3f n = data.second;
        q = (q-n*n.dot(q)).normalized();

        auto shift = sing.second;
        auto rot = mOptimizer.posy() == 3 ? rotate60 : rotate90;

        if (mOptimizer.posy() == 3) {
            Vector3f base = shift.x() * q + shift.y() * rot(q, n);
            dir1.col(ctr) = rot(base, -n);
            dir2.col(ctr) = rot(rot(base, -n), -n);
        } else {
            dir1.col(ctr) = rot(shift.x() * q, -n);
            dir2.col(ctr) = shift.y() * q;
        }
        color.col(ctr) = (shift.array().abs() <= 1).all() ? yellow : orange;
        ctr++;
    }

    int version = mRes.iterationsO();
    mPositionSingularityShader.bind();
    mPositionSingularityShader.uploadAttrib("position", position, version);
    mPositionSingularityShader.uploadAttrib("color", color, version);
    mPositionSingularityShader.uploadAttrib("normal", normal, version);
    mPositionSingularityShader.uploadAttrib("dir1", dir1, version);
    mPositionSingularityShader.uploadAttrib("dir2", dir2, version);
    mPositionSingularityBox->setValue(std::to_string(size));
    return true;
}

void Viewer::drawContents() {
    if (!mProcessEvents) {
        mFBO.blit();
        return;
    }

#ifdef VISUALIZE_ERROR
    static int lastUpdate = -1;
    if (lastUpdate != mRes.iterationsQ() + mRes.iterationsO()) {
        std::lock_guard<ordered_lock> lock(mRes.mutex());
        VectorXf error = mOptimizer.error();
        char header[20], footer[20];
        memset(header, 0, 20);
        if (error.size() > 0)
            snprintf(header, 20, "%.2e", error[error.size()-1]);
        snprintf(footer, 20, "Iteration %i", mRes.iterationsQ());
        for (int i=0; i<error.size(); ++i)
            error[i] = std::log(error[i]);
        if (error.size() > 0) {
            error.array() -= error.minCoeff();
            error.array() /= error.maxCoeff();
        }
        mGraph->setValues(error);
        mGraph->setHeader(header);
        mGraph->setFooter(footer);
        lastUpdate = mRes.iterationsQ() + mRes.iterationsO();
    }
#endif

    bool canRefresh = mRes.levels() > 0 && mDrawIndex == 0, overpaint = false;

    if (mOptimizer.active() && mSolveOrientationBtn->pushed())
        mSolveOrientationBtn->setProgress(mOptimizer.progress());
    else
        mSolveOrientationBtn->setProgress(1.f);

    if (mOptimizer.active() && mSolvePositionBtn->pushed())
        mSolvePositionBtn->setProgress(mOptimizer.progress());
    else
        mSolvePositionBtn->setProgress(1.f);

    if (canRefresh && (mLayers[OrientationFieldSingularities]->checked() ||
                       mOrientationAttractor->pushed()) &&
        refreshOrientationSingularities())
        repaint();

    if (canRefresh && (mLayers[PositionFieldSingularities]->checked() ||
                       mPositionAttractor->pushed()) &&
        refreshPositionSingularities())
        repaint();

    if (canRefresh && mLayers[FlowLines]->checked() && !mSolveOrientationBtn->pushed() &&
        mRes.iterationsQ() != mFlowLineShader.attribVersion("position"))
        traceFlowLines();

    if (!mOptimizer.active()) {
        if (mSolveOrientationBtn->pushed()) {
            mSolveOrientationBtn->setPushed(false);
            refreshOrientationSingularities();
            if (mContinueWithPositions) {
                mSolvePositionBtn->setPushed(true);
                mSolvePositionBtn->changeCallback()(true);
                mContinueWithPositions = false;
            }
        }
        if (mSolvePositionBtn->pushed()) {
            mSolvePositionBtn->setPushed(false);
            refreshPositionSingularities();
        }
    }

    if (canRefresh && (mLayers[OrientationField]->checked() ||
                       (mLayers[InputMesh]->checked() &&
                        mVisualizeBox->selectedIndex() == 1)) &&
        mRes.iterationsQ() != mMeshShader44.attribVersion("tangent")) {
        MatrixXf Q_gpu(3, mRes.size() + mCreaseMap.size());
        Q_gpu.topLeftCorner(3, mRes.size()) = mRes.Q(0);
        for (auto &c : mCreaseMap)
            Q_gpu.col(c.first) = Q_gpu.col(c.second);
        int version = mRes.iterationsQ();
        mMeshShader44.bind();
        mMeshShader44.uploadAttrib("tangent", Q_gpu, version);
        repaint();
    }

    if (canRefresh && (mLayers[PositionField]->checked() ||
                       (mLayers[InputMesh]->checked() ||
                        mVisualizeBox->selectedIndex() == 1)) &&
        mRes.iterationsO() != mMeshShader44.attribVersion("uv")) {
        MatrixXf O_gpu(3, mRes.size() + mCreaseMap.size());
        O_gpu.topLeftCorner(3, mRes.size()) = mRes.O(0);
        for (auto &c : mCreaseMap)
            O_gpu.col(c.first) = O_gpu.col(c.second);
        int version = mRes.iterationsO();
        mMeshShader44.bind();
        mMeshShader44.uploadAttrib("uv", O_gpu, version);
        if (mLayers[PositionField]->checked())
            repaint();
        else if (mLayers[InputMesh]->checked() && !mNeedsRepaint)
            overpaint = true;
    }

    if (!mNeedsRepaint && !overpaint) {
        mFBO.blit();
        drawOverlay();
        return;
    }

    mFBO.bind();
    if (mDrawIndex == 0 && !overpaint) {
        glClearColor(mBackground[0], mBackground[1], mBackground[2], 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }

    Eigen::Matrix4f model, view, proj;
    computeCameraMatrices(model, view, proj);
    Eigen::Vector4f civ =
        (view * model).inverse() * Eigen::Vector4f(0.0f, 0.0f, 0.0f, 1.0f);

    if (mRes.levels() == 0) {
        mFBO.release();
        mFBO.blit();
        return;
    }

    glDisable(GL_BLEND);
    glDisable(GL_STENCIL_TEST);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_DEPTH_TEST);
    glLineWidth(1.0f);

    bool pointcloud = mRes.F().size() == 0 && mRes.V().size() > 0;

    /* UV checker on the input: its triangles as loaded, with their UVs */
    if (mInputUVStale) {
        mInputUVStale = false;
        uploadInputUVs();
    }
    const bool inputUVs = mInputUVBox && mInputUVBox->checked() && mInputUVFaces > 0 && !pointcloud;

    std::function<void(uint32_t, uint32_t)> drawFunctor[LayerCount];
    drawFunctor[InputMesh] = [&](uint32_t offset, uint32_t count) {
        if (inputUVs) {
            mInputUVShader.bind();
            mInputUVShader.setUniform("model", model);
            mInputUVShader.setUniform("view", view);
            mInputUVShader.setUniform("proj", proj);
            mInputUVShader.setUniform("light_position", Vector3f(0.0f, 0.3f, 5.0f));
            bindUVImage(mInputUVShader);
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(1.0, 1.0);
            mInputUVShader.drawIndexed(GL_TRIANGLES, offset, count);
            glDisable(GL_POLYGON_OFFSET_FILL);
            glBindTexture(GL_TEXTURE_2D, 0);
            return;
        }
        glDepthFunc(overpaint ? GL_EQUAL : GL_LEQUAL);
        SerializableGLShader *shader = nullptr;
        if (mOptimizer.posy() == 4) {
            if (!pointcloud)
                shader = mOptimizer.rosy() == 2 ? &mMeshShader24 : &mMeshShader44;
            else
                shader = mOptimizer.rosy() == 2 ? &mPointShader24 : &mPointShader44;
        } else {
            if (!pointcloud)
                shader = &mMeshShader63;
            else
                shader = &mPointShader63;
        }
        bool show_uvs = mMeshShader44.attribVersion("uv") > 0 &&
                        mVisualizeBox->selectedIndex() == 1;
        shader->bind();
        shader->setUniform("show_uvs", show_uvs ? 1.0f : 0.0f);
        shader->setUniform("light_position", Vector3f(0.0f, 0.3f, 5.0f));
        shader->setUniform("model", model);
        shader->setUniform("view", view);
        shader->setUniform("proj", proj);
        if (!pointcloud) {
            shader->setUniform("camera_local", Vector3f(civ.head(3)));
            shader->setUniform("scale", mRes.scale());
        } else {
            shader->setUniform("point_size", (Float) mMeshStats.mAverageEdgeLength);
        }
        shader->setUniform("inv_scale", 1.0f / mRes.scale());
        shader->setUniform("fixed_color", Vector4f(Vector4f::Zero()));
        shader->setUniform("base_color", mBaseColor, false);
        shader->setUniform("specular_color", mSpecularColor, false);
        shader->setUniform("interior_factor", mInteriorFactor, false);
        shader->setUniform("edge_factor_0", mEdgeFactor0, false);
        shader->setUniform("edge_factor_1", mEdgeFactor1, false);
        shader->setUniform("edge_factor_2", mEdgeFactor2, false);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(1.0, 1.0);
        if (!pointcloud)
            shader->drawIndexed(GL_TRIANGLES, offset, count);
        else
            shader->drawArray(GL_POINTS, offset, count);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDepthFunc(GL_LEQUAL);
    };

    drawFunctor[InputMeshWireframe] = [&](uint32_t offset, uint32_t count) {
        if (mFBO.samples() == 1) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        mMeshShader44.bind();
        mMeshShader44.setUniform("show_uvs", 0.0f);
        mMeshShader44.setUniform("model", model);
        mMeshShader44.setUniform("view", view);
        mMeshShader44.setUniform("proj", proj);
        mMeshShader44.setUniform("fixed_color", Vector4f(0.067f, 0.067f, 0.067f, 1.0f));
        mMeshShader44.setUniform("camera_local", Vector3f(civ.head(3)));
        glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        mMeshShader44.drawIndexed(GL_TRIANGLES, offset, count);
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        if (mFBO.samples() == 1)
            glDisable(GL_BLEND);
    };

    drawFunctor[OrientationField] = [&](uint32_t offset, uint32_t count) {
        mOrientationFieldShader.bind();
        mOrientationFieldShader.setUniform("mvp", Eigen::Matrix4f(proj * view * model));
        mOrientationFieldShader.setUniform("offset", (Float) mMeshStats.mAverageEdgeLength * (1.0f/5.0f));
        mOrientationFieldShader.setUniform("scale", (Float) mMeshStats.mAverageEdgeLength * 0.4f
                * std::pow((Float) 2, mOrientationFieldSizeSlider->value() * 4 - 2));
        mOrientationFieldShader.setUniform("rosy", mOptimizer.rosy());
        mOrientationFieldShader.drawArray(GL_POINTS, offset, count);
    };

    drawFunctor[FlowLines] = [&](uint32_t offset, uint32_t count) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        mFlowLineShader.bind();
        mFlowLineShader.setUniform("mvp", Eigen::Matrix4f(proj * view * model));
        mFlowLineShader.setUniform("alpha", 0.5f);
        mFlowLineShader.drawIndexed(GL_TRIANGLES, offset, count);
        glDisable(GL_BLEND);
    };

    drawFunctor[OrientationFieldSingularities] = [&](uint32_t offset, uint32_t count) {
        mOrientationSingularityShader.bind();
        mOrientationSingularityShader.setUniform("mvp", Eigen::Matrix4f(proj * view * model));
        mOrientationSingularityShader.setUniform("point_size", mRes.scale() * 0.4f
         * std::pow((Float) 2, mOrientationFieldSingSizeSlider->value() * 4 - 2));
        mOrientationSingularityShader.drawArray(GL_POINTS, offset, count);
    };

    drawFunctor[PositionField] = [&](uint32_t offset, uint32_t count) {
        mPositionFieldShader.bind();
        mPositionFieldShader.setUniform("mvp", Eigen::Matrix4f(proj * view * model));
        mPositionFieldShader.setUniform("scale", (Float) mMeshStats.mAverageEdgeLength);
        mPositionFieldShader.setUniform("fixed_color", hex_color(0x4ADE80));
        glPointSize(3.0f * mPixelRatio);
        mPositionFieldShader.drawArray(GL_POINTS, offset, count);
    };

    drawFunctor[PositionFieldSingularities] = [&](uint32_t offset, uint32_t count) {
        mPositionSingularityShader.bind();
        mPositionSingularityShader.setUniform("mvp", Eigen::Matrix4f(proj * view * model));
        mPositionSingularityShader.setUniform("point_size", mRes.scale() * 0.4f
         * std::pow((Float) 2, mPositionFieldSingSizeSlider->value() * 4 - 2));
        mPositionSingularityShader.drawArray(GL_POINTS, offset, count);
    };

    drawFunctor[OutputMesh] = [&](uint32_t offset, uint32_t count) {
        mOutputMeshShader.bind();
        mOutputMeshShader.setUniform("model", model);
        mOutputMeshShader.setUniform("view", view);
        mOutputMeshShader.setUniform("proj", proj);
        mOutputMeshShader.setUniform("light_position", Vector3f(0.0f, 0.3f, 5.0f));
        const bool outputUVs = mOutputUVBox && mOutputUVBox->checked() &&
                               mUVExtracted.cols() == mF_extracted.size();
        if (outputUVs)
            bindUVImage(mOutputMeshShader);
        else
            mOutputMeshShader.setUniform("textured", 0.0f);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(1.0, 1.0);
        mOutputMeshShader.drawIndexed(GL_TRIANGLES, offset, count);
        glDisable(GL_POLYGON_OFFSET_FILL);
        if (outputUVs)
            glBindTexture(GL_TEXTURE_2D, 0);
    };

    drawFunctor[OutputMeshWireframe] = [&](uint32_t offset, uint32_t count) {
        if (mFBO.samples() == 1) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        mOutputMeshWireframeShader.bind();
        mOutputMeshWireframeShader.setUniform("mvp", Eigen::Matrix4f(proj * view * model));
        mOutputMeshWireframeShader.drawArray(GL_LINES, offset, count);
        if (mFBO.samples() == 1)
            glDisable(GL_BLEND);
    };

    drawFunctor[FaceLabels] = [&](uint32_t offset, uint32_t count) {
        nvgBeginFrame(mNVGContext, mSize[0], mSize[1], mPixelRatio);
        nvgFontSize(mNVGContext, 14.0f);
        nvgFontFace(mNVGContext, "sans-bold");
        nvgTextAlign(mNVGContext, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        const MatrixXf &V = mRes.V(), &N = mRes.N();
        const MatrixXu &F = mRes.F();
        nvgFillColor(mNVGContext, Color(200, 200, 255, 200));

        for (uint32_t i=offset; i<offset+count; ++i) {
            Vector4f pos;
            pos << (1.0f / 3.0f) * (V.col(F(0, i)) + V.col(F(1, i)) +
                                    V.col(F(2, i))).cast<float>(), 1.0f;
            Vector3f n = (N.col(F(0, i)) + N.col(F(1, i)) + N.col(F(2, i))).normalized();

            Vector3f ray_origin = pos.head<3>() + n * pos.cwiseAbs().maxCoeff() * 1e-4f;
            Eigen::Vector3f coord = project(Vector3f((model * pos).head<3>()), view, proj, mSize);
            if (coord.x() < -50 || coord.x() > mSize[0] + 50 || coord.y() < -50 || coord.y() > mSize[1] + 50)
                continue;
            if (!mBVH->rayIntersect(Ray(ray_origin, civ.head<3>() - ray_origin, 0.0f, 1.1f)))
                nvgText(mNVGContext, coord.x(), mSize[1] - coord.y(), std::to_string(i).c_str(), nullptr);
        }
        nvgEndFrame(mNVGContext);
    };

    drawFunctor[VertexLabels] = [&](uint32_t offset, uint32_t count) {
        nvgBeginFrame(mNVGContext, mSize[0], mSize[1], mPixelRatio);
        nvgFontSize(mNVGContext, 14.0f);
        nvgFontFace(mNVGContext, "sans-bold");
        nvgTextAlign(mNVGContext, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        const MatrixXf &V = mRes.V(), &N = mRes.N();
        nvgFillColor(mNVGContext, Color(200, 255, 200, 200));
        for (uint32_t i=offset; i<offset+count; ++i) {
            Vector4f pos;
            pos << V.col(i).cast<float>(), 1.0f;
            Vector3f n = N.col(i);

            Vector3f ray_origin = pos.head<3>() + n * pos.cwiseAbs().maxCoeff() * 1e-4f;
            Eigen::Vector3f coord = project(Vector3f((model * pos).head<3>()), view, proj, mSize);
            if (coord.x() < -50 || coord.x() > mSize[0] + 50 || coord.y() < -50 || coord.y() > mSize[1] + 50)
                continue;
            if (!mBVH->rayIntersect(Ray(ray_origin, civ.head<3>() - ray_origin, 0.0f, 1.1f)))
                nvgText(mNVGContext, coord.x(), mSize[1] - coord.y(), std::to_string(i).c_str(), nullptr);
        }
        nvgEndFrame(mNVGContext);
    };

    uint32_t drawAmount[LayerCount], blockSize[LayerCount];
    bool checked[LayerCount];
    drawAmount[InputMesh] = inputUVs ? mInputUVFaces : !pointcloud ? mRes.F().cols() : mRes.V().cols();
    drawAmount[InputMeshWireframe] = mRes.F().cols();
    drawAmount[OrientationField] = mRes.size();
    drawAmount[FlowLines] = mFlowLineFaces;
    drawAmount[PositionField] = mRes.size();
    drawAmount[OrientationFieldSingularities] = mOrientationSingularities.size();
    drawAmount[PositionFieldSingularities] = mPositionSingularities.size();
    drawAmount[OutputMesh] = mOutputMeshFaces;
    drawAmount[OutputMeshWireframe] = mOutputMeshLines;
    drawAmount[FaceLabels] = mRes.F().cols();
    drawAmount[VertexLabels] = mRes.size();

    for (int i=0; i<LayerCount; ++i)
        checked[i] = mLayers[i]->checked();

    checked[OrientationFieldSingularities] |= mOrientationAttractor->pushed();
    checked[PositionFieldSingularities] |= mPositionAttractor->pushed();

    for (int i=0; i<LayerCount; ++i) {
        blockSize[i] = 200000;
        if (checked[i] == false)
            drawAmount[i] = 0;
    }

    blockSize[InputMesh] = blockSize[OutputMesh] = blockSize[FlowLines] = 1000000;
    blockSize[FaceLabels] = 20000;
    blockSize[VertexLabels] = 20000;

    const int drawOrder[] = {
        InputMesh,
        InputMeshWireframe,
        OrientationField,
        OrientationFieldSingularities,
        PositionField,
        PositionFieldSingularities,
        OutputMesh,
        OutputMeshWireframe,
        FlowLines,
        FaceLabels,
        VertexLabels
    };

    if (mFBO.samples() == 1) {
        glEnable(GL_LINE_SMOOTH);
        glHint(GL_LINE_SMOOTH_HINT, GL_NICEST);
    }

    bool finished = true;
    for (uint64_t j=0, base = 0; j<sizeof(drawOrder)/sizeof(int); ++j) {
        uint32_t i = drawOrder[j];

        if (mDrawIndex - base < drawAmount[i]) {
            uint32_t remaining = drawAmount[i] - (mDrawIndex - base);
            uint32_t drawNow = std::min(blockSize[i], remaining);
            drawFunctor[i](mDrawIndex - base, drawNow);
            mDrawIndex += drawNow;
            if (drawNow < remaining) {
                finished = false;
                break;
            }
        }
        base += drawAmount[i];
    }

    if (mFBO.samples() == 1)
        glDisable(GL_LINE_SMOOTH);

    if (finished) {
        mNeedsRepaint = false;
        mDrawIndex = 0;
    } else {
        mNeedsRepaint = true;
        glfwPostEmptyEvent();
    }

    mFBO.release();
    mFBO.blit();
    drawOverlay();
}

void Viewer::refreshStrokes() {
    if (mRes.F().size() == 0)
        return;
    const Float thickness = mMeshStats.mAverageEdgeLength / 1.5f;
    const Float eps = mMeshStats.mAverageEdgeLength / 3.0f;

    uint32_t nVertices = 0, nTriangles = 0;
    for (auto const &curve : mStrokes) {
        nVertices += curve.second.size() * 2;
        nTriangles += (curve.second.size() - 1) * 2;
    }
    MatrixXu indices(3, nTriangles);
    MatrixXf position(3, nVertices);
    MatrixXu8 color(4, nVertices);

    uint32_t triangleIdx = 0, vertexIdx = 0;

    for (auto const &stroke : mStrokes) {
        auto const &curve = stroke.second;
        bool edgeStroke = stroke.first == 1;
        /* Your strokes are orange (comb) or white (edge brush) */
        Vector4u8 cvalue;
        if (edgeStroke)
            cvalue << (uint8_t) 0xF5, (uint8_t) 0xF5, (uint8_t) 0xF5, (uint8_t) 220;
        else
            cvalue << (uint8_t) 0xFB, (uint8_t) 0x92, (uint8_t) 0x3C, (uint8_t) 220;

        position.col(vertexIdx) = curve[0].p;
        color.col(vertexIdx++) << cvalue[0], cvalue[1], cvalue[2], (uint8_t) 0x00;
        position.col(vertexIdx) = curve[0].p;
        color.col(vertexIdx++) << cvalue[0], cvalue[1], cvalue[2], (uint8_t) (edgeStroke ? 0xFF : 0x00);

        for (uint32_t i=1; i<curve.size(); ++i) {
            indices.col(triangleIdx++) << vertexIdx, vertexIdx-2, vertexIdx-1;
            indices.col(triangleIdx++) << vertexIdx, vertexIdx-1, vertexIdx+1;

            Vector3f t = curve[i].p - curve[i-1].p, n = curve[i].n;
            t = n.cross((t - n.dot(t) * n).normalized());
            Float thicknessP = (1-std::pow((2*((i+1) / (Float) curve.size())-1), 2.0f)) * thickness;
            position.col(vertexIdx) = curve[i].p + t * thicknessP + n*eps;
            color.col(vertexIdx++) << cvalue[0], cvalue[1], cvalue[2], (uint8_t) 0x00;
            position.col(vertexIdx) = curve[i].p - t * thicknessP + n*eps;
            color.col(vertexIdx++) << cvalue[0], cvalue[1], cvalue[2], (uint8_t) (edgeStroke ? 0xFF : 0x00);
        }
    }

    mStrokeShader.bind();
    mStrokeShader.uploadAttrib("position", position);
    mStrokeShader.uploadAttrib("color", color);
    mStrokeShader.uploadIndices(indices);
    mStrokeFaces = nTriangles;

    const MatrixXu &F = mRes.F();
    const MatrixXf &N = mRes.N(), &V = mRes.V();
    const VectorXu &E2E = mRes.E2E();

    mRes.clearConstraints();
    if (mAlignToBoundariesBox->checked() || (mKeepBorderBox && mKeepBorderBox->checked())) {
        for (uint32_t i=0; i<3*F.cols(); ++i) {
            if (E2E[i] == INVALID) {
                uint32_t i0 = F(i%3, i/3);
                uint32_t i1 = F((i+1)%3, i/3);
                Vector3f p0 = V.col(i0), p1 = V.col(i1);
                Vector3f edge = p1-p0;
                if (edge.squaredNorm() > 0) {
                    edge.normalize();
                    mRes.CO().col(i0) = p0;
                    mRes.CO().col(i1) = p1;
                    mRes.CQ().col(i0) = mRes.CQ().col(i1) = edge;
                    mRes.CQw()[i0] = mRes.CQw()[i1] = mRes.COw()[i0] =
                        mRes.COw()[i1] = 1.0f;
                }
            }
        }
    }

    for (auto const &stroke : mStrokes) {
        auto const &curve = stroke.second;
        for (uint32_t i=0; i<curve.size(); ++i) {
            Vector3f tangent;
            if (i == 0)
                tangent = curve[1].p - curve[0].p;
            else if (i == curve.size() - 1)
                tangent = curve[curve.size()-1].p - curve[curve.size()-2].p;
            else
                tangent = curve[i+1].p - curve[i-1].p;
            tangent.normalize();

            for (int j=0; j<3; ++j) {
                uint32_t v = F(j, curve[i].f);
                Vector3f tlocal = tangent;
                tlocal -= tlocal.dot(N.col(v)) * N.col(v);
                tlocal.normalize();

                mRes.CQ().col(v) = tlocal;
                mRes.CQw()[v] = 1.0f;

                if (stroke.first == 1) {
                    mRes.CO().col(v) = curve[i].p;
                    mRes.COw()[v] = 1.0f;
                }
            }
        }
    }
    mRes.propagateConstraints(mOptimizer.rosy(), mOptimizer.posy());
}

void Viewer::drawOverlay() {
    if (mRes.F().size() == 0)
        return;
    std::string message = "";

    Eigen::Matrix4f model, view, proj;
    computeCameraMatrices(model, view, proj);

    /* after a selection change, the highlight waits longer than a double
       click: the first time, finding the mesh of each face can hold the
       interface a moment, and the second click of a double click (open
       the mesh alone, no highlight needed) would come too late */
    if (mHighlightStale && glfwGetTime() - mHighlightAsked >= 0.4) {
        mHighlightStale = false;
        uploadHighlight();
    } else if (mHighlightStale) {
        repaint();
    }
    if (mHighlightFaces > 0) {
        /* the selected meshes, orange over the surface */
        mHighlightShader.bind();
        mHighlightShader.setUniform("mvp", Eigen::Matrix4f(proj * view * model));
        mHighlightShader.setUniform("alpha", 0.35f);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(-2.0f, -2.0f);
        glEnable(GL_CULL_FACE);   /* as the meshes: only the faces turned to the camera */
        glCullFace(GL_BACK);
        glFrontFace(GL_CCW);
        mHighlightShader.drawIndexed(GL_TRIANGLES, 0, mHighlightFaces);
        glDisable(GL_CULL_FACE);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDisable(GL_BLEND);
    }

    if (mLayers[BrushStrokes]->checked() || toolActive()) {
        mStrokeShader.bind();
        mStrokeShader.setUniform("mvp", Eigen::Matrix4f(proj * view * model));
        mStrokeShader.setUniform("alpha", 0.85f);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        mStrokeShader.drawIndexed(GL_TRIANGLES, 0, mStrokeFaces);
        glDisable(GL_BLEND);
    }

    if (mOrientationComb->pushed())
        message = "Selected tool: Orientation Comb";
    else if (mOrientationAttractor->pushed())
        message = "Selected tool: Orientation Singularity Attractor";
    else if (mOrientationScareBrush->pushed())
        message = "Selected tool: Orientation Singularity Scaring Brush";
    else if (mEdgeBrush->pushed())
        message = "Selected tool: Edge Brush";
    else if (mPositionAttractor->pushed())
        message = "Selected tool: Position Singularity Attractor";
    else if (mPositionScareBrush->pushed())
        message = "Selected tool: Position Singularity Scaring Brush";
    else
        return;

    auto ctx = mNVGContext;
    int delIcon = nvgImageIcon(ctx, delete_stroke);

    nvgBeginFrame(ctx, mSize[0], mSize[1], mPixelRatio);

    if (!mScreenCurve.empty()) {
        nvgBeginPath(ctx);
        nvgStrokeColor(ctx, Color(255, 100));
        nvgStrokeWidth(ctx, 4);
        nvgMoveTo(ctx, mScreenCurve[0].x(), mScreenCurve[0].y());

        for (uint32_t i=1; i<mScreenCurve.size(); ++i)
            nvgLineTo(ctx, mScreenCurve[i].x(), mScreenCurve[i].y());
        nvgStroke(ctx);
    }

    /* Tool indicator */
    int height = 20, width;
    nvgFontFace(ctx, "sans-bold");
    nvgFontSize(ctx, height);
    width = nvgTextBounds(ctx, 0, 0, message.c_str(), nullptr, nullptr);
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, mSize[0] - width - 15, 10, width + 10, height + 10, 3);
    nvgFillColor(ctx, Color(0, 100));
    nvgFill(ctx);
    nvgFillColor(ctx, Color(255, 255));
    nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
    nvgText(ctx, mSize[0] - width - 10, 15, message.c_str(), nullptr);

    Eigen::Vector4f civ =
        (view * model).inverse() * Eigen::Vector4f(0.0f, 0.0f, 0.0f, 1.0f);

    for (auto const &stroke : mStrokes) {
        auto const &curve = stroke.second;
        Vector4f pos;
        pos << curve[0].p + curve[0].n * mMeshStats.mAverageEdgeLength/10, 1.0f;
        Eigen::Vector3f coord = project(Vector3f((model * pos).head<3>()), view, proj, mSize);
        coord.y() = mSize[1] - coord.y() - 16; coord.x() -= 16;

        if (!mBVH->rayIntersect(Ray(pos.head<3>(), (civ-pos).head<3>(), 0.0f, 1.0f))) {
            NVGpaint imgPaint = nvgImagePattern(
                ctx, coord.x(), coord.y(), 32, 32, 0, delIcon, 0.6f);
            nvgBeginPath(ctx);
            nvgRect(ctx, coord.x(), coord.y(), 32, 32);
            nvgFillPaint(ctx, imgPaint);
            nvgFill(ctx);
        }
    }

    nvgEndFrame(ctx);
}

void Viewer::repaint() {
    mDrawIndex = 0;
    mNeedsRepaint = true;
    glfwPostEmptyEvent();
}

bool Viewer::scrollEvent(const Vector2i &p, const Vector2f &rel) {
    if (!Screen::scrollEvent(p, rel)) {
        mCamera.zoom = std::max(0.1, mCamera.zoom * (rel.y() > 0 ? 1.1 : 0.9));
        repaint();
    }
    return true;
}

bool Viewer::toolActive() const {
    return
        mOrientationComb->pushed() || mOrientationAttractor->pushed() || mOrientationScareBrush->pushed() ||
        mEdgeBrush->pushed() || mPositionAttractor->pushed() || mPositionScareBrush->pushed();
}

bool Viewer::mouseMotionEvent(const Vector2i &p, const Vector2i &rel,
                              int button, int modifiers) {
    if (mMenuBar.mouseMotion(p))
        return true;
    if (mClickPending && (p - mClickStart).cwiseAbs().maxCoeff() > 4)
        mClickPending = false;
    if (mDrag && toolActive()) {
        mScreenCurve.push_back(p);
        return true;
    }

    if (!Screen::mouseMotionEvent(p, rel, button, modifiers)) {
        if (mCamera.arcball.motion(p)) {
            repaint();
        } else if (mTranslate) {
            Eigen::Matrix4f model, view, proj;
            computeCameraMatrices(model, view, proj);
            float zval = project(mMeshStats.mWeightedCenter.cast<float>(), view * model, proj, mSize).z();
            Eigen::Vector3f pos1 = unproject(Eigen::Vector3f(p.x(), mSize.y() - p.y(), zval), view * model, proj, mSize);
            Eigen::Vector3f pos0 = unproject(Eigen::Vector3f(mTranslateStart.x(), mSize.y() - mTranslateStart.y(), zval), view * model, proj, mSize);
            mCamera.modelTranslation = mCamera.modelTranslation_start + (pos1-pos0);
            repaint();
        } else if (mZoomButton >= 0) {
            /* right or up: closer */
            const Vector2i d = p - mZoomStart;
            mCamera.zoom = std::max(0.1f, mZoomStartValue * std::exp((float) (d.x() - d.y()) * 0.005f));
            repaint();
        }
    }
    return true;
}

bool Viewer::mouseButtonEvent(const Vector2i &p, int button, bool down, int modifiers) {
    if (mMenuBar.mouseButton(p, button, down))
        return true;
    const bool alt = (modifiers & GLFW_MOD_ALT) != 0;
    const bool mayaNavigates = mNavigation == NavigationMaya && alt;
    if (!Screen::mouseButtonEvent(p, button, down, modifiers)) {
        if (toolActive() && button == GLFW_MOUSE_BUTTON_1 && !mayaNavigates) {
            bool drag = down && button == GLFW_MOUSE_BUTTON_1;
            if (drag == mDrag)
                return false;
            Eigen::Matrix4f model, view, proj;
            computeCameraMatrices(model, view, proj);
            Eigen::Vector4f civ =
                (view * model).inverse() * Eigen::Vector4f(0.0f, 0.0f, 0.0f, 1.0f);
            mDrag = drag;
            bool attractor = mOrientationAttractor->pushed() || mPositionAttractor->pushed();

            if (drag) {
                /* Check whether a stroke should be deleted */
                mScreenCurve.clear();
                if (!attractor) {
                    for (auto it = mStrokes.begin(); it != mStrokes.end(); ++it) {
                        auto &curve = it->second;
                        Vector4f pos;
                        pos << curve[0].p + curve[0].n * mMeshStats.mAverageEdgeLength/10, 1.0f;
                        Eigen::Vector3f coord = project(Vector3f((model * pos).head<3>()), view, proj, mSize);
                        coord.y() = mSize[1] - coord.y();
                        if ((coord.head<2>() - p.cast<float>()).norm() > 16)
                            continue;
                        if (!mBVH->rayIntersect(Ray(pos.head<3>(), (civ-pos).head<3>(), 0.0f, 1.0f))) {
                            mStrokes.erase(it);
                            mDrag = false;
                            refreshStrokes();
                            mContinueWithPositions = mEdgeBrush->pushed();
                            mSolveOrientationBtn->setPushed(true);
                            mSolveOrientationBtn->changeCallback()(true);
                            return true;
                        }
                    }
                }
                mScreenCurve.push_back(p);
            } else {
                std::vector<CurvePoint> curve;
                const MatrixXf &N = mRes.N();
                const MatrixXu &F = mRes.F();

                for (uint32_t i=0; i<mScreenCurve.size(); ++i) {
                    Eigen::Vector3f pos1 = unproject(Eigen::Vector3f(mScreenCurve[i].x(), mSize.y() - mScreenCurve[i].y(), 0.0f), view * model, proj, mSize);
                    Eigen::Vector3f pos2 = unproject(Eigen::Vector3f(mScreenCurve[i].x(), mSize.y() - mScreenCurve[i].y(), 1.0f), view * model, proj, mSize);

                    Ray ray(pos1, (pos2-pos1).normalized());
                    Vector2f uv;
                    uint32_t f;
                    Float t;

                    if (!mBVH->rayIntersect(ray, f, t, &uv)) {
                        mScreenCurve.clear();
                        return false;
                    }

                    CurvePoint pt;
                    pt.p = ray(t);
                    pt.n = ((1 - uv.sum()) * N.col(F(0, f)) + uv.x() * N.col(F(1, f)) + uv.y() * N.col(F(2, f))).normalized();
                    pt.f = f;
                    curve.push_back(pt);
                }
                mScreenCurve.clear();
                int strokeType = 0;
                if (mEdgeBrush->pushed())
                    strokeType = 1;

                if (smooth_curve(mBVH, mRes.E2E(), curve, attractor)) {
                    if (attractor) {
                        std::vector<uint32_t> curve_faces;
                        for (auto it = curve.rbegin(); it != curve.rend(); ++it)
                            curve_faces.push_back(it->f);
                        setLevel(0);
                        if (mOrientationAttractor->pushed()) {
                            mSolveOrientationBtn->setPushed(true);
                            mSolveOrientationBtn->changeCallback()(true);
                        } else {
                            mSolvePositionBtn->setPushed(true);
                            mSolvePositionBtn->changeCallback()(true);
                        }
                        mOptimizer.moveSingularity(curve_faces, mOrientationAttractor->pushed());
                    } else {
                        mStrokes.push_back(std::make_pair(strokeType, curve));
                        refreshStrokes();
                        mContinueWithPositions = mEdgeBrush->pushed();
                        mSolveOrientationBtn->setPushed(true);
                        mSolveOrientationBtn->changeCallback()(true);
                    }
                }
            }
        } else if (down) {
            /* what a drag does, per the navigation of the Preferences:
               1 orbit, 2 pan, 3 zoom */
            const bool shift = (modifiers & GLFW_MOD_SHIFT) != 0, ctrl = (modifiers & GLFW_MOD_CONTROL) != 0;
            const bool left = button == GLFW_MOUSE_BUTTON_1, middle = button == GLFW_MOUSE_BUTTON_3,
                       right = button == GLFW_MOUSE_BUTTON_2;
            int action = 0;
            if (mNavigation == NavigationMaya)
                action = alt ? (left ? 1 : middle ? 2 : right ? 3 : 0) : middle ? 2 : 0;
            else if (mNavigation == NavigationBlender)
                action = middle ? (shift ? 2 : ctrl ? 3 : 1) : 0;
            else
                action = left ? (modifiers == 0 ? 1 : modifiers == GLFW_MOD_SHIFT ? 2 : 0) : (right || middle) ? 2 : 0;
            if (left && !mayaNavigates) {
                mClickPending = true;
                mClickStart = p;
            }
            if (action == 1) {
                mCamera.arcball.button(p, true);
                mOrbitButton = button;
            } else if (action == 2) {
                mCamera.modelTranslation_start = mCamera.modelTranslation;
                mTranslate = true;
                mTranslateStart = p;
                mPanButton = button;
            } else if (action == 3) {
                mZoomButton = button;
                mZoomStart = p;
                mZoomStartValue = mCamera.zoom;
            }
        }
    }
    if (!down) {
        if (button == GLFW_MOUSE_BUTTON_1 && mClickPending) {
            mClickPending = false;
            if (!toolActive())
                pickObject(p, modifiers);
        }
        if (button == mOrbitButton) {
            mCamera.arcball.button(p, false);
            mOrbitButton = -1;
        }
        if (button == mPanButton) {
            mTranslate = false;
            mPanButton = -1;
        }
        if (button == mZoomButton)
            mZoomButton = -1;
        mDrag = false;
    }
    return true;
}

/* A left click in the viewport: the mesh under the cursor selected in the
   Outliner, its row shown (Shift or Ctrl: added, or removed when it was);
   a click in the void clears the selection */
void Viewer::pickObject(const Vector2i &p, int modifiers) {
    if (!mProject || !mOutliner || !mBVH || mRes.F().size() == 0)
        return;
    Eigen::Matrix4f model, view, proj;
    computeCameraMatrices(model, view, proj);
    const Eigen::Vector3f a = unproject(Eigen::Vector3f(p.x(), mSize.y() - p.y(), 0.0f), view * model, proj, mSize);
    const Eigen::Vector3f b = unproject(Eigen::Vector3f(p.x(), mSize.y() - p.y(), 1.0f), view * model, proj, mSize);
    const Vector3f dir = (b - a).normalized();
    const MatrixXu &F = mRes.F();
    const MatrixXf &V = mRes.V();
    /* the first face turned to the camera: the viewport does not draw the
       others (a ceiling seen from above) */
    uint32_t f;
    Float t, from = 0;
    Vector2f uv;
    bool hit = false;
    for (int k = 0; k < 256 && !hit; ++k) {
        if (!mBVH->rayIntersect(Ray(a, dir, from, std::numeric_limits<Float>::infinity()), f, t, &uv))
            break;
        const Vector3f p0 = V.col(F(0, f)), n = (Vector3f(V.col(F(1, f))) - p0).cross(Vector3f(V.col(F(2, f))) - p0);
        hit = n.dot(dir) < 0;
        from = t + mMeshStats.mAverageEdgeLength * 1e-4f;
    }
    int object = -1;
    if (hit) {
        if (mOpenObject >= 0)
            object = mOpenObject;
        else if (faceObjects() && f < mFaceObject.size())
            object = mFaceObject[f];
    }
    const bool toggle = (modifiers & (GLFW_MOD_SHIFT | GLFW_MOD_CONTROL)) != 0;
    if (object < 0 && toggle)
        return;
    std::set<int> selection;
    if (toggle)
        selection = mOutliner->selection();
    if (object >= 0) {
        if (toggle && selection.count(object))
            selection.erase(object);
        else
            selection.insert(object);
    }
    mOutliner->setSelection(selection);
    if (object >= 0 && selection.count(object))
        mOutliner->reveal(object);
    refreshOutliner();
    refreshHighlight();
}

/* F: the camera on the selected meshes (whole scene view), else on the
   whole mesh */
void Viewer::frameSelection() {
    const MatrixXf &V = mRes.V();
    const MatrixXu &F = mRes.F();
    if (V.size() == 0)
        return;
    Eigen::Vector3f lo = Eigen::Vector3f::Constant(std::numeric_limits<float>::infinity()), hi = -lo;
    if (mOutliner && mOpenObject < 0 && !mOutliner->selection().empty() && faceObjects()) {
        const std::set<int> &selection = mOutliner->selection();
        for (std::ptrdiff_t f = 0; f < F.cols(); ++f) {
            if (!selection.count(mFaceObject[(size_t) f]))
                continue;
            for (int r = 0; r < F.rows(); ++r) {
                lo = lo.cwiseMin(V.col(F(r, f)).cast<float>());
                hi = hi.cwiseMax(V.col(F(r, f)).cast<float>());
            }
        }
    }
    float margin = 0.8f;   /* a selected mesh: some room around it */
    if (!(lo.x() <= hi.x())) {
        lo = mMeshStats.mAABB.min.cast<float>();
        hi = mMeshStats.mAABB.max.cast<float>();
        margin = 1.0f;
    }
    const float whole = (mMeshStats.mAABB.max - mMeshStats.mAABB.min).cast<float>().maxCoeff();
    const float extent = std::max((hi - lo).maxCoeff(), whole * 1e-5f);
    mCamera.modelTranslation = -(lo + hi) * 0.5f;
    mCamera.zoom = std::max(0.1f, margin * whole / extent);
    repaint();
}

void Viewer::loadInput(std::string filename, Float creaseAngle, Float scale,
                      int face_count, int vertex_count, int rosy, int posy, int knn_points) {
    std::string extension;
    if (filename.size() > 4)
        extension = str_tolower(filename.substr(filename.size()-4));

    if (filename.empty()) {
        filename = fileDialog({
            {"obj", "Wavefront OBJ"},
            {"ply", "Stanford PLY"},
            {"abc", "Alembic"},
            {"usd", "USD"},
            {"usda", "USD (text)"},
            {"usdc", "USD (binary)"},
            {"usdz", "USD (package)"},
            {"aln", "Aligned point cloud"}
        }, false);
        if (filename == "")
            return;
    } else if (extension != ".ply" && extension != ".obj" && extension != ".abc" && extension != ".aln" &&
               !usd::is_usd_file(filename))
        filename = filename + ".ply";

    if (!std::isfinite(creaseAngle)) {
        if (filename.find("fandisk") != std::string::npos || filename.find("cube_twist") != std::string::npos)
            creaseAngle = 20;
        else
            creaseAngle = -1;
    }

    /* Load triangle mesh data */
    MatrixXu F;
    MatrixXf V, N;
    uint64_t polygons = 0;

    mOperationStart = mLastProgressMessage = glfwGetTime();
    mProcessEvents = false;
    glfwMakeContextCurrent(nullptr);

    try {
        mPendingUVs.clear();
        load_mesh_or_pointcloud(filename, F, V, N, mProgress, &polygons, &mPendingUVs, &mUnits);
    } catch (const std::exception &e) {
        new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
        glfwMakeContextCurrent(mGLFWWindow);
        mProcessEvents = true;
        return;
    }
    mFilename = filename;
    const size_t slash = filename.find_last_of("/\\");
    loadMesh(F, V, N, polygons, slash == std::string::npos ? filename : filename.substr(slash + 1), creaseAngle,
             scale, face_count, vertex_count, rosy, posy, knn_points);
}

void Viewer::loadMesh(MatrixXu &F, MatrixXf &V, MatrixXf &N, uint64_t polygons, const std::string &name,
                      Float creaseAngle, Float scale, int face_count, int vertex_count, int rosy, int posy,
                      int knn_points) {
    /* the caller released the GL context and stopped the events */
    /* UV checker: the input as loaded, when it has UVs (callers set
       mPendingUVs just before) */
    mInputUVs = std::move(mPendingUVs);
    mPendingUVs.clear();
    if (!mInputUVs.empty() && F.size() > 0) {
        mInputF0 = F;
        mInputV0 = V;
    } else {
        mInputUVs.clear();
        mInputF0.resize(3, 0);
        mInputV0.resize(3, 0);
    }
    mInputUVStale = true;
    mUVExtracted.resize(2, 0);
    MatrixXu F_gpu;
    MatrixXf V_gpu, N_gpu;
    VectorXf A;
    AdjacencyMatrix adj = nullptr;
    mInputPolygons = polygons;
    if (!std::isfinite(creaseAngle))
        creaseAngle = -1;
    bool pointcloud = F.size() == 0;
    {
        mInputInfoLabel->setCaption(name + "  \xC2\xB7  " + (pointcloud
            ? group_thousands((uint64_t) V.cols()) + " points"
            : group_thousands(mInputPolygons) + " faces"));
        performLayout(mNVGContext);   /* the caption may wrap onto two lines */
    }

    {
        std::lock_guard<ordered_lock> lock(mRes.mutex());
        mOptimizer.stop();
    }

    if (mBVH) {
        delete mBVH;
        mBVH = nullptr;
    }

    mMeshStats = compute_mesh_stats(F, V, mDeterministic, mProgress);

    if (pointcloud) {
        mBVH = new BVH(&F, &V, &N, mMeshStats.mAABB);
        mBVH->build(mProgress);
        adj = generate_adjacency_matrix_pointcloud(V, N, mBVH, mMeshStats, knn_points, mDeterministic, mProgress);
        A.resize(V.cols());
        A.setConstant(1.0f);
    }

    if (scale < 0 && vertex_count < 0 && face_count < 0) {
        if (mInputPolygons > 0) {
            /* Interface default: 100% of the input polygons (same face
               count ratio as facesPerVertex(); pure quad is on for posy 4) */
            cout << "No target vertex count/face count/scale argument provided. "
                    "Setting to the default of 100% of the input polygons." << endl;
            vertex_count = (int) std::max<uint64_t>(1, std::min<uint64_t>(
                (uint64_t) std::numeric_limits<int>::max(), mInputPolygons / (posy == 4 ? 4 : 2)));
        } else {
            cout << "No target vertex count/face count/scale argument provided. "
                    "Setting to the default of 1/16 * input vertex count." << endl;
            vertex_count = V.cols() / 16;
        }
    }

    if (scale > 0) {
        Float face_area = posy == 4 ? (scale*scale) : (std::sqrt(3.f)/4.f*scale*scale);
        face_count = mMeshStats.mSurfaceArea / face_area;
        vertex_count = posy == 4 ? face_count : (face_count / 2);
    } else if (face_count > 0) {
        Float face_area = mMeshStats.mSurfaceArea / face_count;
        vertex_count = posy == 4 ? face_count : (face_count / 2);
        scale = posy == 4 ? std::sqrt(face_area) : (2*std::sqrt(face_area * std::sqrt(1.f/3.f)));
    } else if (vertex_count > 0) {
        face_count = posy == 4 ? vertex_count : (vertex_count * 2);
        Float face_area = mMeshStats.mSurfaceArea / face_count;
        scale = posy == 4 ? std::sqrt(face_area) : (2*std::sqrt(face_area * std::sqrt(1.f/3.f)));
    }

    cout << "Output mesh goals (approximate)" << endl;
    cout << "   Vertex count         = " << vertex_count << endl;
    cout << "   Face count           = " << face_count << endl;
    cout << "   Edge length          = " << scale << endl;

    mInputBorder = pointcloud ? BorderCurves() : extract_border(F, V);
    if (!pointcloud) {
        /* Subdivide the mesh if necessary */
        if (mMeshStats.mMaximumEdgeLength*2 > scale || mMeshStats.mMaximumEdgeLength > mMeshStats.mAverageEdgeLength * 2) {
            VectorXu V2E, E2E;
            cout << "Input mesh is too coarse for the desired output edge length "
                    "(max input mesh edge length=" << mMeshStats.mMaximumEdgeLength
                 << "), subdividing .." << endl;
            build_dedge(F, V, V2E, E2E, mBoundaryVertices, mNonmanifoldVertices,
                        mProgress);
            subdivide(F, V, V2E, E2E, mBoundaryVertices,
                      mNonmanifoldVertices, std::min(scale/2, (Float) mMeshStats.mAverageEdgeLength*2), mDeterministic, mProgress);
            mMeshStats = compute_mesh_stats(F, V, mDeterministic, mProgress);
        }
    } else {
        mBoundaryVertices.resize(V.cols());
        mNonmanifoldVertices.resize(V.cols());
        mBoundaryVertices.setConstant(false);
        mNonmanifoldVertices.setConstant(false);
    }

    mRes.free();
    mRes.setF(std::move(F));
    mRes.setV(std::move(V));

    if (!pointcloud) {
        VectorXu V2E, E2E;
        /* Build a directed edge data structure */
        build_dedge(mRes.F(), mRes.V(), V2E, E2E, mBoundaryVertices,
                mNonmanifoldVertices, mProgress);

        /* Compute an adjacency matrix */
        //AdjacencyMatrix adj = generate_adjacency_matrix_cotan(
            //mRes.F(), mRes.V(), V2E, E2E, mNonmanifoldVertices, mProgress);
        adj = generate_adjacency_matrix_uniform(
            mRes.F(), V2E, E2E, mNonmanifoldVertices, mProgress);
        mRes.setAdj(std::move(adj));

        /* Generate crease normals. This changes F and V */
        mCreaseMap.clear();
        mCreaseSet.clear();
        if (creaseAngle >= 0) {
            V_gpu = mRes.V();
            F_gpu = mRes.F();
            generate_crease_normals(F_gpu, V_gpu, V2E, E2E, mBoundaryVertices,
                                    mNonmanifoldVertices, creaseAngle, N_gpu, mCreaseMap, mProgress);
            N = N_gpu.topLeftCorner(3, mRes.V().cols());
        } else {
            generate_smooth_normals(mRes.F(), mRes.V(), V2E, E2E, mNonmanifoldVertices, N, mProgress);
        }
        for (auto const &kv : mCreaseMap)
            mCreaseSet.insert(kv.second);
        mCreaseAngle = creaseAngle;

        compute_dual_vertex_areas(mRes.F(), mRes.V(), V2E, E2E, mNonmanifoldVertices, A);

        mRes.setE2E(std::move(E2E));
    }
    mRes.setAdj(std::move(adj));
    mRes.setN(std::move(N));
    mRes.setA(std::move(A));

    setTargetScale(scale);
    mRes.build(mDeterministic, mProgress);
    mRes.resetSolution();

    mStrokes.clear();
    if (!mBVH) {
        mBVH = new BVH(&mRes.F(), &mRes.V(), &mRes.N(), mMeshStats.mAABB);
        mBVH->build(mProgress);
    } else {
        mBVH->setData(&mRes.F(), &mRes.V(), &mRes.N());
    }

    mRes.printStatistics();
    mBVH->printStatistics();

    showProgress("Uploading to GPU", 0.0f);

    glfwMakeContextCurrent(mGLFWWindow);
    mMeshShader63.invalidateAttribs();
    mMeshShader44.invalidateAttribs();
    mMeshShader24.invalidateAttribs();
    mPointShader63.invalidateAttribs();
    mPointShader44.invalidateAttribs();
    mPointShader24.invalidateAttribs();
    mFlowLineShader.invalidateAttribs();
    mStrokeShader.invalidateAttribs();
    mOrientationFieldShader.invalidateAttribs();
    mPositionFieldShader.invalidateAttribs();
    mPositionSingularityShader.invalidateAttribs();
    mOrientationSingularityShader.invalidateAttribs();
    mOutputMeshWireframeShader.invalidateAttribs();
    mOutputMeshShader.invalidateAttribs();

    mMeshShader44.bind();

    if (V_gpu.size() > 0) {
        mMeshShader44.uploadAttrib("position", V_gpu);
        if (mUseHalfFloats)
            mMeshShader44.uploadAttrib_half("normal", N_gpu);
        else
            mMeshShader44.uploadAttrib("normal", N_gpu);
        MatrixXf N_data(3, mRes.size() + mCreaseMap.size());
        N_data.topLeftCorner(3, mRes.size()) = mRes.N();
        for (auto &c : mCreaseMap)
            N_data.col(c.first) = N_data.col(c.second);
        if (mUseHalfFloats)
            mMeshShader44.uploadAttrib_half("normal_data", N_data);
        else
            mMeshShader44.uploadAttrib("normal_data", N_data);
        N_data.resize(0, 0);
    } else {
        mMeshShader44.uploadAttrib("position", mRes.V());
        if (mUseHalfFloats)
            mMeshShader44.uploadAttrib_half("normal", mRes.N());
        else
            mMeshShader44.uploadAttrib("normal", mRes.N());
        if (mMeshShader44.hasAttrib("normal_data"))
            mMeshShader44.freeAttrib("normal_data");
    }

    MatrixXu8 C = MatrixXu8::Zero(4, V.cols());
    mMeshShader44.uploadAttrib("color", C);
    C.resize(0, 0);

    if (!pointcloud) {
        if (F_gpu.size() > 0)
            mMeshShader44.uploadIndices(F_gpu);
        else
            mMeshShader44.uploadIndices(mRes.F());
    }

    MatrixXf Q_gpu(3, mRes.size() + mCreaseMap.size());
    Q_gpu.topLeftCorner(3, mRes.size()) = mRes.Q(0);
    for (auto &c : mCreaseMap)
        Q_gpu.col(c.first) = Q_gpu.col(c.second);
    mMeshShader44.uploadAttrib("tangent", Q_gpu);
    Q_gpu.resize(0, 0);

    MatrixXf O_gpu(3, mRes.size() + mCreaseMap.size());
    O_gpu.topLeftCorner(3, mRes.size()) = mRes.O(0);
    for (auto &c : mCreaseMap)
        O_gpu.col(c.first) = O_gpu.col(c.second);
    mMeshShader44.uploadAttrib("uv", O_gpu);
    O_gpu.resize(0, 0);

    cout << endl << "GPU statistics:" << endl;
    cout << "    Vertex buffers      : " << memString(mMeshShader44.bufferSize()) << endl;

    shareGLBuffers();

    resetState();
    setSymmetry(rosy, posy);
    /* Targets above this vertex count need a finer input (re-tessellation) */
    mUnsafeVertexCount = std::numeric_limits<Float>::infinity();
    if (!pointcloud) {
        Float el = mMeshStats.mMaximumEdgeLength * 2;
        Float fc = mMeshStats.mSurfaceArea / (rosy == 4 ? (el*el) : (std::sqrt(3.f)/4.f*el*el));
        mUnsafeVertexCount = posy == 4 ? fc : (fc / 2);
    }
    setTargetScale(scale);

    mCamera.modelTranslation = -mMeshStats.mWeightedCenter.cast<float>();
    mCamera.modelZoom = 3.0f / (mMeshStats.mAABB.max - mMeshStats.mAABB.min).cwiseAbs().maxCoeff();
    mFaceObject.clear();
    mHighlightStale = true;
    refreshUVChecker();
    mProgressWindow->setVisible(false);
    mProcessEvents = true;
}

void Viewer::shareGLBuffers() {
    if (!mMeshShader44.hasAttrib("position"))
        return;

    if (!mMeshShader44.hasAttrib("normal_data")) {
        mMeshShader44.bind();
        mMeshShader44.shareAttrib(mMeshShader44, "normal", "normal_data");
    }

    for (auto sh : { &mMeshShader24, &mMeshShader63, &mPointShader24, &mPointShader44, &mPointShader63 }) {
        sh->bind();
        sh->shareAttrib(mMeshShader44, "position");
        sh->shareAttrib(mMeshShader44, "normal");
        sh->shareAttrib(mMeshShader44, "tangent");
        sh->shareAttrib(mMeshShader44, "uv");
        sh->shareAttrib(mMeshShader44, "color");

        if (sh->name().find("mesh") != std::string::npos && mRes.F().size() > 0) {
            sh->shareAttrib(mMeshShader44,
                mMeshShader44.hasAttrib("normal_data") ? "normal_data" : "normal", "normal_data");
            sh->shareAttrib(mMeshShader44, "indices");
        }
    }

    mOrientationFieldShader.bind();
    mOrientationFieldShader.shareAttrib(mMeshShader44, "position");
    mOrientationFieldShader.shareAttrib(mMeshShader44, "normal");
    mOrientationFieldShader.shareAttrib(mMeshShader44, "tangent");

    mPositionFieldShader.bind();
    mPositionFieldShader.shareAttrib(mMeshShader44, "uv");
    mPositionFieldShader.shareAttrib(mMeshShader44, "normal");
}

void Viewer::showProgress(const std::string &_caption, Float value) {
    std::string caption = _caption + " ..";
    tbb::spin_mutex::scoped_lock lock(mProgressMutex);
    float newValue = mProgressBar->value();
    if (mProgressLabel->caption() != caption) {
        newValue = 0;
        mProgressLabel->setCaption(caption);
    }

    if (value >= 0)
        newValue = value; /* Positive: absolute progress values */
    else
        newValue -= value; /* Negative: relative progress values (OpenMP) */

    mProgressBar->setValue(newValue);

    double time = glfwGetTime();
    if (time - mLastProgressMessage < 0.05 &&
        (value != 0 || time - mOperationStart < 1))
        return;
    glfwMakeContextCurrent(mGLFWWindow);
    mProgressWindow->setVisible(true);
    Vector2i prefSize = mProgressWindow->preferredSize(mNVGContext);
    if (prefSize.x() > mProgressWindow->size().x()) {
        mProgressWindow->setSize(prefSize);
        mProgressWindow->performLayout(mNVGContext);
    }
    mProgressWindow->center();
    mProgressWindow->requestFocus();
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
            GL_STENCIL_BUFFER_BIT);
    nvgBeginFrame(mNVGContext, mSize[0], mSize[1], mPixelRatio);
    draw(mNVGContext);
    nvgEndFrame(mNVGContext);
#if !defined(__APPLE__)
    glfwPollEvents();
#endif
    glfwSwapBuffers(mGLFWWindow);
    mLastProgressMessage = glfwGetTime();
    glfwMakeContextCurrent(nullptr);
}

/* ------------------------------------------------------------------------- */
/*  Projects, scenes, Outliner and menus                                     */
/* ------------------------------------------------------------------------- */

static std::string base_name(const std::string &path) {
    const size_t s = path.find_last_of("/\\");
    return s == std::string::npos ? path : path.substr(s + 1);
}

static std::string lower_extension(const std::string &path) {
    const size_t dot = path.rfind('.'), slash = path.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return std::string();
    return str_tolower(path.substr(dot));
}

static bool is_scene_file(const std::string &path) {
    const std::string ext = lower_extension(path);
    return ext == ".abc" || ext == ".obj" || usd::is_usd_file(path);
}

static std::string quote_arg(const std::string &s) {
    return s.find_first_of(" *?\"") == std::string::npos && !s.empty() ? s : "\"" + s + "\"";
}

void Viewer::buildMenus() {
    auto hasProject = [this] { return mProject != nullptr && !busy(); };
    auto hasResult = [this] {
        if (!mProject || busy())
            return false;
        for (const ProjectObject &o : mProject->objects)
            if (o.state == ObjectState::Done)
                return true;
        return false;
    };
    mMenuBar.addMenu("File", {
        MenuItem::item("New", "Ctrl+N", [this] { newProject(); }),
        MenuItem::item("Open...", "Ctrl+O", [this] { openFile(""); }),
        MenuItem::sub("Open recent", [this] {
            std::vector<MenuItem> items;
            for (const std::string &f : recentFiles()) {
                /* the name, its folder muted on the right */
                const std::string dir = f.substr(0, f.size() - base_name(f).size());
                std::string folder = base_name(dir.empty() ? dir : dir.substr(0, dir.size() - 1));
                items.push_back(MenuItem::item(base_name(f), folder, [this, f] { openFile(f); }));
            }
            if (items.empty())
                items.push_back(MenuItem::item("(no recent file)", "", nullptr, [] { return false; }));
            return items;
        }),
        MenuItem::line(),
        MenuItem::item("Save", "Ctrl+S", [this] { saveProject(false); }, hasProject),
        MenuItem::item("Save as...", "Ctrl+Shift+S", [this] { saveProject(true); }, hasProject),
        MenuItem::line(),
        MenuItem::item("Import legacy state...", "", [this] { loadState(""); }, [this] { return !busy(); }),
        MenuItem::item("Export mesh...", "", [this] { exportMesh(); },
                       [this] { return mF_extracted.size() > 0 && !busy(); }),
        MenuItem::item("Write scene...", "", [this] { writeScene(); }, hasResult),
        MenuItem::line(),
        MenuItem::item("Preferences...", "", [this] { showPreferences(); }),
        MenuItem::item("Open .imd files with Instant Meshes", "", [this] {
            std::string error;
            if (register_imd_files(error))
                new MessageDialog(this, MessageDialog::Type::Information, "Projects",
                                  "A double click on a .imd file now opens it here (for your user account).");
            else
                new MessageDialog(this, MessageDialog::Type::Warning, "Projects", "Not registered: " + error);
        }),
        MenuItem::line(),
        MenuItem::item("Quit", "Ctrl+Q", [this] {
            if (closeRequested())
                glfwSetWindowShouldClose(mGLFWWindow, GL_TRUE);
        }),
    });
    mMenuBar.addMenu("Scene", {
        MenuItem::item("Process checked meshes", "", [this] { processChecked(); }, hasProject),
        MenuItem::item("Cancel processing", "", [this] { cancelProcessing(); }, [this] { return busy(); }),
        MenuItem::line(),
        MenuItem::item("Open selected mesh", "", [this] {
            if (mOutliner->selection().size() == 1)
                openObject(*mOutliner->selection().begin());
        }, [this] { return hasProjectSelection(); }),
        MenuItem::item("Show the whole scene", "", [this] { openWholeScene(); },
                       [this] { return mProject && mOpenObject >= 0 && !busy(); }),
        MenuItem::item("Use the viewport result", "", [this] { useViewportResult(); },
                       [this] { return mProject && mF_extracted.size() > 0 && !busy(); }),
        MenuItem::item("Frame the selection", "F", [this] { frameSelection(); },
                       [this] { return mRes.V().size() > 0; }),
        MenuItem::line(),
        MenuItem::item("Copy the command line", "", [this] {
            glfwSetClipboardString(mGLFWWindow, commandLine().c_str());
            mBatchLabel->setCaption("Command line copied to the clipboard");
        }, hasProject),
        MenuItem::line(),
        MenuItem::item("Show the Outliner", "", [this] {
            mOutlinerWindow->setVisible(!mOutlinerWindow->visible());
        }),
    });
    mMenuBar.addMenu("Help", {
        MenuItem::item("About Instant Meshes", "", [this] { mAboutBtn->callback()(); }),
    });
}

bool Viewer::hasProjectSelection() const {
    return mProject && !busy() && mOutliner && mOutliner->selection().size() == 1;
}

void Viewer::buildOutliner() {
    Window *win = new Window(this, "Outliner");
    win->setId("outliner");
    win->setLayout(new GroupLayout(12, 5, 12, 0));
    mOutlinerWindow = win;
    const int inner = OutlinerWidth - 24;

    mOutlinerInfo = new Label(win, "No scene: File > Open (.abc, .obj, .usd, .imd)");
    mOutlinerInfo->setColor(Color(163, 163, 163, 255));
    mOutlinerInfo->setFixedWidth(inner);

    mFilterBox = new TextBox(win, "");
    mFilterBox->setEditable(true);
    mFilterBox->setAlignment(TextBox::Alignment::Left);
    mFilterBox->setFixedSize(Vector2i(inner, 25));
    mFilterBox->setTooltip("Filter: a part of the name (Rock), or a pattern (*Rock*, Props/*)");
    mFilterBox->setCallback([&](const std::string &v) {
        mOutliner->setFilter(v);
        return true;
    });

    mOutliner = new OutlinerView(win);
    mOutliner->setFixedSize(Vector2i(inner, 200));
    mOutliner->openCallback = [&](int i) { openObject(i); };
    mOutliner->changeCallback = [&] { setDirty(); refreshOutliner(); refreshHighlight(); };

    section(win, "Selected meshes");
    Widget *row = new Widget(win);
    row->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    mObjectTargetBox = new TextBox(row, "50%");
    mObjectTargetBox->setEditable(true);
    mObjectTargetBox->setFixedSize(Vector2i(80, 25));
    mObjectTargetBox->setTooltip("Their own target: a percentage (50%) or a face count (5000), like -m");
    Button *set = new Button(row, "Set target");
    set->setFixedSize(Vector2i(100, 25));
    set->setCallback([&] { setSelectedTarget(false); });
    Button *clear = new Button(row, "Clear");
    clear->setFixedSize(Vector2i(64, 25));
    clear->setTooltip("Back to the default target");
    clear->setCallback([&] { setSelectedTarget(true); });
    mOpenObjectBtn = new Button(row, "Open", ENTYPO_ICON_EYE);
    mOpenObjectBtn->setFixedSize(Vector2i(inner - 80 - 100 - 64 - 12, 25));
    mOpenObjectBtn->setTooltip("Open the selected mesh alone in the viewport (or double click it)");
    mOpenObjectBtn->setCallback([&] {
        if (mOutliner->selection().size() == 1)
            openObject(*mOutliner->selection().begin());
    });

    section(win, "Scene");
    Widget *others = new Widget(win);
    others->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 8));
    new Label(others, "Default target");
    mOthersBox = new TextBox(others, "");
    mOthersBox->setEditable(true);
    mOthersBox->setFixedSize(Vector2i(80, 25));
    mOthersBox->setTooltip("--others: the target of the meshes without their own (empty: kept unchanged)");
    mOthersBox->setCallback([&](const std::string &v) {
        if (!mProject)
            return true;
        FaceTarget t;
        try {
            t = v.empty() ? FaceTarget() : parse_face_target(v);
        } catch (const std::exception &e) {
            new MessageDialog(this, MessageDialog::Type::Warning, "Default target", e.what());
            return false;
        }
        auto apply = [this](const FaceTarget &target) {
            {
                std::lock_guard<std::mutex> lock(mProjectLock);
                mProject->options.others = target;
            }
            setDirty();
            refreshOutliner();
        };
        /* "2" is 2 faces: almost surely a percentage without its % */
        if (t.count > 0 && t.count < 100) {
            const std::string n = std::to_string(t.count);
            auto dlg = new MessageDialog(this, MessageDialog::Type::Question, "Default target",
                                         n + " faces per mesh, or " + n + "% of their polygons?",
                                         n + "%", n + " faces", true);
            mAskingTarget = true;
            dlg->setCallback([this, n, t, apply](int result) {
                mAskingTarget = false;
                if (result == 0) {
                    mOthersBox->setValue(n + "%");
                    apply(parse_face_target(n + "%"));
                } else {
                    apply(t);
                }
            });
            return true;
        }
        apply(t);
        return true;
    });
    mUVBox = new DropDown(others, { "UVs: none", "UVs: transfer", "UVs: unwrap" });
    mUVBox->setFixedSize(Vector2i(inner - 80 - 8 - 8 - 105, 25));
    mUVBox->setTooltip("--uv: the UVs of the new meshes, transferred from the original or unwrapped (xatlas)");
    mUVBox->setCallback([&](int i) {
        mExportUVBox->setSelectedIndex(i);
        setDirty();
    });

    Widget *checks1 = new Widget(win), *checks2 = new Widget(win), *checks3 = new Widget(win);
    for (Widget *row : { checks1, checks2, checks3 })
        row->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    mKeepBorderBox = new CheckBox(checks1, "Keep border", [&](bool) {
        setDirty();
        if (mKeepBorderBox->checked())
            mAlignToBoundariesBox->setChecked(true);   /* implied, as -b */
        refreshStrokes();
    });
    mKeepBorderBox->setTooltip("--keep-border: objects touching along their borders stay closed; in the "
                               "viewport too (Extract mesh), with the alignment to boundaries");
    mProxyBox = new CheckBox(checks1, "USD proxies", [&](bool) { setDirty(); refreshOutliner(); });
    mProxyBox->setTooltip("--proxy: keep the meshes, add the new ones as their proxies, in a proxy layer "
                          "that the scene references (USD scenes)");
    mDeterministicBox = new CheckBox(checks2, "Deterministic", [&](bool checked) {
        setDirty();
        mDeterministic = checked;   /* the viewport too, from the next mesh opened */
    });
    mDeterministicBox->setTooltip("-d: the same result on every run (slower)");
    mDeterministicBox->setChecked(mDeterministic);
    mSkipFailedBox = new CheckBox(checks2, "Skip failed", [&](bool) { setDirty(); });
    mSkipFailedBox->setTooltip("--skip-failed, for the command line: here a mesh that fails is kept unchanged");
    mKeepShapeBox = new CheckBox(checks3, "Keep shape", [&](bool) { setDirty(); });
    mKeepShapeBox->setTooltip("--keep-shape: a mesh that lost thin parts is remeshed again finer (up to 5 "
                              "attempts, slower); one that needs all its faces is kept as it is");
    for (Widget *row : { checks1, checks2, checks3 })
        for (Widget *c : row->children())
            c->setFixedSize(Vector2i(inner / 2 - 2, 22));

    Widget *run = new Widget(win);
    run->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    mProcessBtn = new Button(run, "Process checked", ENTYPO_ICON_FLASH);
    mProcessBtn->setBackgroundColor(Color(251, 146, 60, 255));
    mProcessBtn->setTextColor(Color(26, 26, 26, 255));
    mProcessBtn->setFixedSize(Vector2i(inner - 90 - 4, 27));
    mProcessBtn->setTooltip("Remesh the checked meshes that have a target, in the background");
    mProcessBtn->setCallback([&] { processChecked(); });
    mCancelBtn = new Button(run, "Cancel");
    mCancelBtn->setFixedSize(Vector2i(90, 27));
    mCancelBtn->setCallback([&] { cancelProcessing(); });
    mBatchBar = new ProgressBar(win);
    mBatchBar->setFixedSize(Vector2i(inner, 8));
    mBatchLabel = new Label(win, " ");
    mBatchLabel->setFixedSize(Vector2i(inner, 58));   /* three lines: a failure message wraps */
    mBatchLabel->setFontSize(14);
    mBatchLabel->setColor(Color(163, 163, 163, 255));

    Widget *out = new Widget(win);
    out->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    mUseResultBtn = new Button(out, "Use viewport result");
    mUseResultBtn->setFixedSize(Vector2i(inner / 2 - 2, 25));
    mUseResultBtn->setTooltip("The mesh extracted in the viewport becomes the result of the open mesh; "
                              "extracted from the whole scene, it is split back into its meshes");
    mUseResultBtn->setCallback([&] { useViewportResult(); });
    mWriteSceneBtn = new Button(out, "Write scene...", ENTYPO_ICON_EXPORT);
    mWriteSceneBtn->setFixedSize(Vector2i(inner / 2 - 2, 25));
    mWriteSceneBtn->setTooltip("Write the scene with the results (Alembic / OBJ copy, USD layer)");
    mWriteSceneBtn->setCallback([&] { writeScene(); });
    Widget *more = new Widget(win);
    more->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    mShowResultBtn = new Button(more, "Show result", ENTYPO_ICON_EYE);
    mShowResultBtn->setFixedSize(Vector2i(inner / 2 - 2, 25));
    mShowResultBtn->setTooltip("Show the result of the open mesh, or of every done mesh with the whole scene "
                               "(\\ switches between input and output)");
    mShowResultBtn->setCallback([&] { showResults(); });
    mWholeSceneBtn = new Button(more, "Whole scene");
    mWholeSceneBtn->setFixedSize(Vector2i(inner / 2 - 2, 25));
    mWholeSceneBtn->setTooltip("Show the whole scene in the viewport again");
    mWholeSceneBtn->setCallback([&] { openWholeScene(); });
    Widget *last = new Widget(win);
    last->setLayout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 4));
    Button *copy = new Button(last, "Copy command line");
    copy->setFixedSize(Vector2i(inner, 25));
    copy->setTooltip("The same job for the command line (render farm), to the clipboard");
    copy->setCallback([&] {
        if (!mProject)
            return;
        glfwSetClipboardString(mGLFWWindow, commandLine().c_str());
        mBatchLabel->setCaption("Command line copied to the clipboard");
    });
    refreshOutliner();
}

void Viewer::layoutOutliner() {
    if (!mOutlinerWindow || !mOutliner)
        return;
    const int y = MenuBar::Height + 10;
    const int h = std::max(300, mSize.y() - y - 10);
    mOutlinerWindow->setPosition(Vector2i(mSize.x() - OutlinerWidth - 10, y));
    mOutliner->setFixedHeight(1);
    const int others = mOutlinerWindow->preferredSize(mNVGContext).y() - 1;
    mOutliner->setFixedHeight(std::max(120, h - others));
    mOutlinerWindow->setFixedSize(Vector2i(OutlinerWidth, std::max(h, others + 120)));
    performLayout(mNVGContext);
}

void Viewer::refreshOutliner() {
    if (!mOutliner)
        return;
    const bool working = busy();
    bool done = false;
    if (mProject) {
        std::lock_guard<std::mutex> lock(mProjectLock);
        uint64_t faces = 0;
        size_t finished = 0;
        for (const ProjectObject &o : mProject->objects) {
            faces += o.mesh.faces;
            finished += o.state == ObjectState::Done;
        }
        done = finished > 0;
        std::string info = base_name(mProject->source) + "  \xC2\xB7  " + std::to_string(mProject->objects.size()) +
                           " meshes, " + group_thousands(faces) + " faces";
        if (finished > 0)
            info += ", " + std::to_string(finished) + " done";
        mOutlinerInfo->setCaption(info);
        mOutliner->refresh();
    } else {
        mOutlinerInfo->setCaption("No scene: File > Open (.abc, .obj, .usd, .imd)");
    }
    mProcessBtn->setEnabled(mProject && !working);
    mCancelBtn->setEnabled(working);
    mWriteSceneBtn->setEnabled(mProject && !working && done);
    mUseResultBtn->setEnabled(mProject && !working && mF_extracted.size() > 0 && mRes.levels() > 0);
    mOpenObjectBtn->setEnabled(mProject && !working && mOutliner->selection().size() == 1);
    mWholeSceneBtn->setEnabled(mProject && !working && mOpenObject >= 0);
    bool shown = false;
    if (mProject && !working && mRes.levels() > 0) {
        std::lock_guard<std::mutex> lock(mProjectLock);
        if (mOpenObject >= 0) {
            const ProjectObject &o = mProject->objects[(size_t) mOpenObject];
            shown = (o.state == ObjectState::Done || o.state == ObjectState::Stale) && o.result;
        } else {
            shown = done;
        }
    }
    mShowResultBtn->setEnabled(shown);
}

/* The results in the viewport: the open mesh's, or every done mesh with the
   whole scene (in world space, as the scene is shown) */
void Viewer::showResults() {
    if (!mProject || busy() || mRes.levels() == 0)
        return;
    std::vector<Spool::Fetch> fetches;
    {
        std::lock_guard<std::mutex> lock(mProjectLock);
        for (size_t i = 0; i < mProject->objects.size(); ++i) {
            const ProjectObject &o = mProject->objects[i];
            if (!o.result || (o.state != ObjectState::Done && o.state != ObjectState::Stale))
                continue;
            if (mOpenObject < 0 || (int) i == mOpenObject)
                fetches.push_back(o.result);
        }
    }
    if (fetches.empty())
        return;
    try {
        std::vector<MatrixXu> Fs;
        std::vector<MatrixXf> Vs;
        std::vector<MatrixXf> UVs;   /* each result's first UV set, per corner */
        bool allUVs = true;
        int rows = 3;
        size_t faces = 0, vertices = 0;
        for (const Spool::Fetch &f : fetches) {
            MatrixXu F;
            MatrixXf V;
            std::vector<CornerUVs> uvs;
            f(F, V, uvs);
            if (!uvs.empty() && uvs[0].corners.cols() == F.size())
                UVs.push_back(uvs[0].corners);
            else
                allUVs = false;
            rows = std::max(rows, (int) F.rows());
            faces += (size_t) F.cols();
            vertices += (size_t) V.cols();
            Fs.push_back(std::move(F));
            Vs.push_back(std::move(V));
        }
        mUVExtracted.resize(2, 0);   /* none stored: computed if the checker needs them */
        /* one mesh: triangles among quads become (a, b, c, c) */
        mF_extracted.resize(rows, (std::ptrdiff_t) faces);
        mV_extracted.resize(3, (std::ptrdiff_t) vertices);
        size_t f0 = 0, v0 = 0;
        for (size_t k = 0; k < Fs.size(); ++k) {
            for (std::ptrdiff_t i = 0; i < Fs[k].cols(); ++i)
                for (int r = 0; r < rows; ++r)
                    mF_extracted(r, (std::ptrdiff_t) f0 + i) =
                        (uint32_t) v0 + Fs[k](std::min(r, (int) Fs[k].rows() - 1), i);
            mV_extracted.block(0, (std::ptrdiff_t) v0, 3, Vs[k].cols()) = Vs[k];
            if (allUVs) {
                if (k == 0)
                    mUVExtracted.resize(2, (std::ptrdiff_t) faces * rows);
                const int r0 = (int) Fs[k].rows();
                for (std::ptrdiff_t i = 0; i < Fs[k].cols(); ++i)
                    for (int r = 0; r < rows; ++r)
                        mUVExtracted.col(((std::ptrdiff_t) f0 + i) * rows + r) = UVs[k].col(i * r0 + std::min(r, r0 - 1));
            }
            f0 += (size_t) Fs[k].cols();
            v0 += (size_t) Vs[k].cols();
        }
        /* face normals (Newell) */
        mNf_extracted.resize(3, mF_extracted.cols());
        for (std::ptrdiff_t i = 0; i < mF_extracted.cols(); ++i) {
            Vector3f n = Vector3f::Zero();
            for (int r = 0; r < rows; ++r) {
                const Vector3f a = mV_extracted.col(mF_extracted(r, i)),
                               b = mV_extracted.col(mF_extracted((r + 1) % rows, i));
                n += Vector3f((a.y() - b.y()) * (a.z() + b.z()), (a.z() - b.z()) * (a.x() + b.x()),
                              (a.x() - b.x()) * (a.y() + b.y()));
            }
            const Float len = n.norm();
            mNf_extracted.col(i) = len > 0 ? Vector3f(n / len) : Vector3f(0, 0, 1);
        }
    } catch (const std::exception &e) {
        new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
        return;
    }
    uploadOutputMesh();
    mSwitchBtn->setEnabled(true);
    mBatchLabel->setCaption("Showing " + std::string(fetches.size() > 1 ? std::to_string(fetches.size()) + " results"
                                                                        : "the result") +
                            ": " + group_thousands((uint64_t) mF_extracted.cols()) + " faces (\\: input / output)");
    repaint();
}

void Viewer::setDirty(bool dirty) {
    if (dirty && !mProject)
        return;
    mDirty = dirty;
    updateTitle();
}

void Viewer::updateTitle() {
    std::string title = INSTANT_MESHES_TITLE;
    std::string what;
    if (!mProjectFile.empty())
        what = base_name(mProjectFile);
    else if (mProject)
        what = base_name(mProject->source) + " (project not saved)";
    else if (!mFilename.empty())
        what = base_name(mFilename);
    if (!what.empty())
        title += " - " + what;
    if (mDirty)
        title += " *";
    glfwSetWindowTitle(mGLFWWindow, title.c_str());
}

void Viewer::confirm(const std::string &question, const std::function<void()> &then) {
    auto dlg = new MessageDialog(this, MessageDialog::Type::Question, "Unsaved changes", question, "Yes", "No", true);
    dlg->setCallback([then](int result) {
        if (result == 0)
            then();
    });
}

bool Viewer::closeRequested() {
    if (mClosing || (!mDirty && !busy()))
        return true;
    confirm(busy() ? "Meshes are being remeshed. Quit anyway?" : "The project has unsaved changes. Quit anyway?",
            [this] {
                mClosing = true;
                cancelProcessing();
                glfwSetWindowShouldClose(mGLFWWindow, GL_TRUE);
            });
    return false;
}

bool Viewer::dropEvent(const std::vector<std::string> &filenames) {
    if (!filenames.empty())
        openFile(filenames[0]);
    return true;
}

/* Recent files, per user */
/* A file of the user's settings: %APPDATA%\InstantMeshes\<name>.txt, or
   ~/.instantmeshes_<name> */
static std::string settings_path(const std::string &name) {
#if defined(_WIN32)
    const char *base = getenv("APPDATA");
    if (!base)
        return std::string();
    const std::string dir = std::string(base) + "\\InstantMeshes";
    _mkdir(dir.c_str());
    return dir + "\\" + name + ".txt";
#else
    const char *home = getenv("HOME");
    return home ? std::string(home) + "/.instantmeshes_" + name : std::string();
#endif
}

static std::string recent_path() {
    return settings_path("recent");
}

static const char *NavigationNames[] = { "instant meshes", "maya", "blender" };

static std::string navigation_help(int navigation) {
    const std::string select = "Select: left click (Shift or Ctrl: add or remove; in the void: none)\n";
    if (navigation == 1)
        return "Orbit: Alt + left drag\nPan: Alt + middle drag\nZoom: Alt + right drag, or the wheel\n" + select +
               "Frame the selection: F";
    if (navigation == 2)
        return "Orbit: middle drag\nPan: Shift + middle drag\nZoom: Ctrl + middle drag, or the wheel\n" + select +
               "Frame the selection: F or numpad .";
    return "Orbit: left drag\nPan: right drag, or Shift + left drag\nZoom: the wheel\n" + select +
           "Frame the selection: F";
}

void Viewer::loadPreferences() {
    std::ifstream in(settings_path("preferences"));
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq), value = str_tolower(line.substr(eq + 1));
        if (key == "navigation")
            for (int i = 0; i < 3; ++i)
                if (value == NavigationNames[i])
                    mNavigation = i;
    }
}

void Viewer::savePreferences() const {
    std::ofstream out(settings_path("preferences"), std::ios::trunc);
    out << "navigation=" << NavigationNames[mNavigation] << "\n";
}

void Viewer::showPreferences() {
    Window *win = new Window(this, "Preferences");
    win->setModal(true);
    win->setLayout(new GroupLayout(15, 6, 14, 20));
    section(win, "Viewport navigation");
    DropDown *box = new DropDown(win, { "Instant Meshes", "Maya", "Blender" });
    box->setFixedWidth(420);
    box->setSelectedIndex(mNavigation);
    Label *help = new Label(win, navigation_help(mNavigation));
    help->setFixedWidth(420);
    box->setCallback([this, help](int index) {
        mNavigation = index;
        mOrbitButton = mPanButton = mZoomButton = -1;
        help->setCaption(navigation_help(index));
        savePreferences();
        performLayout(mNVGContext);
    });
    Button *close = new Button(win, "Close");
    close->setCallback([win] { win->dispose(); });
    performLayout(mNVGContext);
    win->center();
    win->requestFocus();
}

#if defined(_WIN32) || defined(__APPLE__)
std::string Viewer::fileDialog(const std::vector<std::pair<std::string, std::string>> &types, bool save) {
    return nanogui::file_dialog(types, save);
}
#else
/* Linux: nanogui's zenity call returns garbage when zenity is missing or the
   dialog is cancelled (unfilled buffer), so the dialog is run here */
static std::string shell_quote(const std::string &s) {
    std::string quoted = "'";
    for (char c : s) {
        if (c == '\'')
            quoted += "'\\''";
        else
            quoted += c;
    }
    return quoted + "'";
}

std::string Viewer::fileDialog(const std::vector<std::pair<std::string, std::string>> &types, bool save) {
    const char *zenity = "/usr/bin/zenity";
    if (access(zenity, X_OK) != 0) {
        new MessageDialog(this, MessageDialog::Type::Warning, "File dialog",
                          "The file dialog needs zenity, which is not installed.\n"
                          "Install it (Rocky / RHEL: sudo dnf install zenity),\n"
                          "or pass the file on the command line.");
        return std::string();
    }
    /* each extension in lower and upper case: Linux names are case sensitive */
    auto patterns = [](const std::string &ext) {
        std::string upper = ext;
        for (char &c : upper)
            c = (char) toupper((unsigned char) c);
        return "*." + ext + " *." + upper;
    };
    std::string cmd = std::string(zenity) + " --file-selection";
    if (save)
        cmd += " --save --confirm-overwrite";
    if (!save && types.size() > 1) {
        std::string all = "Supported files |";
        for (const auto &t : types)
            all += " " + patterns(t.first);
        cmd += " --file-filter=" + shell_quote(all);
    }
    for (const auto &t : types)
        cmd += " --file-filter=" + shell_quote(t.second + " (*." + t.first + ") | " + patterns(t.first));
    cmd += " 2>/dev/null";

    FILE *out = popen(cmd.c_str(), "r");
    if (!out)
        return std::string();
    std::string result;
    char buffer[4096];
    while (fgets(buffer, sizeof buffer, out))
        result += buffer;
    if (pclose(out) != 0)
        return std::string(); /* cancelled */
    while (!result.empty() && (result.back() == '\n' || result.back() == '\r'))
        result.pop_back();
    return result;
}
#endif

std::vector<std::string> Viewer::recentFiles() const {
    std::vector<std::string> files;
    std::ifstream in(recent_path());
    std::string line;
    while (std::getline(in, line) && files.size() < 10)
        if (!line.empty())
            files.push_back(line);
    return files;
}

void Viewer::addRecent(const std::string &file) {
    std::vector<std::string> files = recentFiles();
    files.erase(std::remove_if(files.begin(), files.end(),
                               [&](const std::string &f) { return str_tolower(f) == str_tolower(file); }),
                files.end());
    files.insert(files.begin(), file);
    if (files.size() > 10)
        files.resize(10);
    std::ofstream out(recent_path(), std::ios::trunc);
    for (const std::string &f : files)
        out << f << "\n";
}

void Viewer::openFile(const std::string &name) {
    if (busy())
        return;
    std::string filename = name;
    if (filename.empty()) {
        filename = fileDialog({
            {"imd", "Instant Meshes project"},
            {"abc", "Alembic"},
            {"obj", "Wavefront OBJ"},
            {"usd", "USD"},
            {"usda", "USD (text)"},
            {"usdc", "USD (binary)"},
            {"usdz", "USD (package)"},
            {"ply", "Stanford PLY"},
            {"aln", "Aligned point cloud"}
        }, false);
        if (filename.empty())
            return;
    }
    auto go = [this, filename] {
        if (lower_extension(filename) == ".imd") {
            openProject(filename);
        } else if (is_scene_file(filename)) {
            openScene(filename);
        } else {
            mProject.reset();
            mOutliner->setProject(nullptr, &mProjectLock);
        mHighlightStale = true;
            mHighlightStale = true;
            mProjectFile.clear();
            mOpenObject = -1;
            mDirty = false;
            loadInput(filename);
            addRecent(filename);
            refreshOutliner();
            updateTitle();
        }
    };
    if (mDirty)
        confirm("The project has unsaved changes. Open another file anyway?", go);
    else
        go();
}

void Viewer::openScene(const std::string &filename) {
    std::unique_ptr<Project> project;
    try {
        project = Project::create(filename);
    } catch (const std::exception &e) {
        new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
        return;
    }
    mProject = std::move(project);
    mProjectFile.clear();
    mOpenObject = -1;
    mOutliner->setProject(mProject.get(), &mProjectLock);
    mHighlightStale = true;
    guiToOptions();
    loadInput(filename, std::numeric_limits<Float>::infinity(), -1, -1, -1, mOptimizer.rosy(), mOptimizer.posy());
    addRecent(filename);
    mDirty = false;
    refreshOutliner();
    updateTitle();
}

void Viewer::openProject(const std::string &imd, const std::string &source) {
    std::unique_ptr<Project> project;
    try {
        project = Project::load(imd, source);
    } catch (const std::exception &e) {
        const std::string what = e.what();
        if (what.find("cannot be found") == std::string::npos) {
            new MessageDialog(this, MessageDialog::Type::Warning, "Error", what);
            return;
        }
        auto dlg = new MessageDialog(this, MessageDialog::Type::Question, "Scene not found",
                                     what + ".\n\nWhere is it now?", "Locate...", "Cancel", true);
        dlg->setCallback([this, imd](int result) {
            if (result != 0)
                return;
            const std::string file = fileDialog({ {"abc", "Alembic"}, {"obj", "Wavefront OBJ"},
                {"usd", "USD"}, {"usda", "USD (text)"}, {"usdc", "USD (binary)"}, {"usdz", "USD (package)"} },
                false);
            if (!file.empty())
                openProject(imd, file);
        });
        return;
    }
    mProject = std::move(project);
    mProjectFile = imd;
    mOpenObject = -1;
    mOutliner->setProject(mProject.get(), &mProjectLock);
    mHighlightStale = true;
    const RemeshParams &p = mProject->options.params;
    loadInput(mProject->source, std::numeric_limits<Float>::infinity(), -1, -1, -1, p.rosy, p.posy);
    optionsToGui();
    auto ui = [&](const char *key) {
        auto it = mProject->ui.find(key);
        return it == mProject->ui.end() ? std::string() : it->second;
    };
    mFilterBox->setValue(ui("outliner.filter"));
    mOutliner->setFilter(ui("outliner.filter"));
    mOutliner->setSort(ui("outliner.sort"), ui("outliner.descending") == "1");
    addRecent(imd);
    mDirty = false;
    refreshOutliner();
    updateTitle();
}

void Viewer::clearViewport() {
    {
        std::lock_guard<ordered_lock> lock(mRes.mutex());
        mOptimizer.stop();
    }
    mRes.free();
    if (mBVH) {
        delete mBVH;
        mBVH = nullptr;
    }
    mFilename.clear();
    mInputPolygons = 0;
    mF_extracted.resize(0, 0);
    mUVExtracted.resize(2, 0);
    mV_extracted.resize(0, 0);
    mStrokes.clear();
    mInputInfoLabel->setCaption("No mesh loaded");
    resetState();
    repaint();
}

void Viewer::newProject() {
    if (busy())
        return;
    auto go = [this] {
        mProject.reset();
        mOutliner->setProject(nullptr, &mProjectLock);
        mHighlightStale = true;
        mProjectFile.clear();
        mOpenObject = -1;
        mDirty = false;
        clearViewport();
        refreshOutliner();
        updateTitle();
    };
    if (mDirty)
        confirm("The project has unsaved changes. Start a new one anyway?", go);
    else
        go();
}

void Viewer::saveProject(bool as) {
    if (!mProject || busy()) {
        if (!mProject)
            new MessageDialog(this, MessageDialog::Type::Information, "Save",
                              "A project is made over a scene: open an Alembic, OBJ or USD file first.");
        return;
    }
    std::string file = mProjectFile;
    if (as || file.empty()) {
        file = fileDialog({ {"imd", "Instant Meshes project"} }, true);
        if (file.empty())
            return;
        if (lower_extension(file) != ".imd")
            file += ".imd";
    }
    try {
        captureWork();
        guiToOptions();
        std::lock_guard<std::mutex> lock(mProjectLock);
        mProject->ui["outliner.filter"] = mFilterBox->value();
        mProject->ui["outliner.sort"] = mOutliner->sortKey();
        mProject->ui["outliner.descending"] = mOutliner->sortDescending() ? "1" : "0";
        mProject->save(file);
    } catch (const std::exception &e) {
        new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
        return;
    }
    mProjectFile = file;
    addRecent(file);
    mDirty = false;
    mBatchLabel->setCaption("Saved: " + base_name(file));
    updateTitle();
}

void Viewer::exportMesh() {
    if (mF_extracted.size() == 0)
        return;
    try {
        std::string filename = fileDialog({
            {"obj", "Wavefront OBJ"},
            {"ply", "Stanford PLY"},
            {"abc", "Alembic"},
            {"usda", "USD (text)"},
            {"usdc", "USD (binary)"},
            {"usdz", "USD (package)"}
        }, true);
        if (filename == "")
            return;
        /* UVs: unwrapped, or transferred from the input (read again with its UVs) */
        const RemeshParams::UVMode mode = (RemeshParams::UVMode) mExportUVBox->selectedIndex();
        MatrixXu F0;
        MatrixXf V0, N0;
        std::vector<UVSet> uvs0;
        if (mode == RemeshParams::UVTransfer) {
            if (mProject && mOpenObject >= 0)
                mProject->scene().load(mProject->objects[(size_t) mOpenObject].mesh.path, F0, V0, nullptr, &uvs0);
            else
                load_mesh_or_pointcloud(mFilename, F0, V0, N0, ProgressCallback(), nullptr, &uvs0);
            if (uvs0.empty())
                new MessageDialog(this, MessageDialog::Type::Warning, "UVs",
                                  "The input has no UVs to transfer: the mesh is saved without UVs "
                                  "(choose Unwrap for new ones).");
        }
        const std::vector<CornerUVs> uvs = new_mesh_uvs(F0, V0, uvs0, mF_extracted, mV_extracted, mode,
                                                        base_name(mFilename));
        write_mesh(filename, mF_extracted, mV_extracted, MatrixXf(), mNf_extracted, MatrixXf(), MatrixXf(),
                   ProgressCallback(), uvs, mUnits);
    } catch (const std::exception &e) {
        new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
    }
}

void Viewer::writeScene() {
    if (!mProject || busy())
        return;
    const std::string ext = lower_extension(mProject->source);
    const bool usdScene = usd::is_usd_file(mProject->source), proxies = usdScene && mProxyBox->checked();
    std::vector<std::pair<std::string, std::string>> types;
    if (ext == ".abc")
        types = { {"abc", "Alembic"} };
    else if (ext == ".obj")
        types = { {"obj", "Wavefront OBJ"} };
    else if (proxies)   /* the scene itself, or a copy: its format */
        types = { {ext == ".usda" ? "usda" : ext == ".usd" ? "usd" : "usdc", "USD scene"} };
    else
        types = { {"usda", "USD layer (text)"}, {"usdc", "USD layer (binary)"} };
    std::string file = fileDialog(types, true);
    if (file.empty())
        return;
    if (lower_extension(file).empty())
        file += "." + types[0].first;
    const bool itself = str_tolower(file) == str_tolower(mProject->source);
    if (usdScene && !proxies && itself) {
        new MessageDialog(this, MessageDialog::Type::Warning, "Write scene",
                          "The layer loads the scene: it cannot replace it. Choose another name.");
        return;
    }
    auto write = [this, file] {
        try {
            guiToOptions();
            mProject->write(file);
        } catch (const std::exception &e) {
            new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
            return;
        }
        mBatchLabel->setCaption("Scene written: " + base_name(file));
        setDirty();
    };
    if (proxies && itself) {
        auto dlg = new MessageDialog(this, MessageDialog::Type::Question, "Write scene",
                                     "Add the proxies to the scene itself? It gets a reference to its proxy "
                                     "layer (" + base_name(file) + " stays as it is otherwise).",
                                     "Yes", "No", true);
        dlg->setCallback([write](int result) {
            if (result == 0)
                write();
        });
        return;
    }
    write();
}

RemeshParams Viewer::guiParams() const {
    RemeshParams p;
    p.rosy = mOptimizer.rosy();
    p.posy = mOptimizer.posy();
    p.crease_angle = mCreaseBox->checked() ? mCreaseAngle : -1;
    p.extrinsic = mExtrinsicBox->checked();
    p.align_to_boundaries = mAlignToBoundariesBox->checked();
    p.smooth_iter = (int) std::round(mSmoothSlider->value() * 10);   /* as extractMesh() reads it */
    p.pure_quad = mPureQuadBox->checked();
    p.deterministic = mDeterministicBox->checked();
    p.keep_border = mKeepBorderBox->checked();
    p.keep_shape = mKeepShapeBox->checked();
    p.uv = (RemeshParams::UVMode) mUVBox->selectedIndex();
    return p;
}

void Viewer::guiToOptions() {
    if (!mProject)
        return;
    std::lock_guard<std::mutex> lock(mProjectLock);
    mProject->options.params = guiParams();
    mProject->options.proxy = mProxyBox->checked();
    mProject->options.skipFailed = mSkipFailedBox->checked();
}

void Viewer::optionsToGui() {
    if (!mProject)
        return;
    const ProjectOptions &o = mProject->options;
    setSymmetry(o.params.rosy, o.params.posy);
    mPureQuadBox->setChecked(o.params.pure_quad && o.params.posy == 4);
    mExtrinsicBox->setChecked(o.params.extrinsic);
    mOptimizer.setExtrinsic(o.params.extrinsic);
    mAlignToBoundariesBox->setChecked(o.params.align_to_boundaries);
    mSmoothBox->setValue(std::to_string(o.params.smooth_iter));
    mSmoothSlider->setValue(o.params.smooth_iter / 10.f);
    mDeterministicBox->setChecked(o.params.deterministic);
    mDeterministic = o.params.deterministic;
    mKeepBorderBox->setChecked(o.params.keep_border);
    mKeepShapeBox->setChecked(o.params.keep_shape);
    mUVBox->setSelectedIndex((int) o.params.uv);
    mExportUVBox->setSelectedIndex((int) o.params.uv);
    mProxyBox->setChecked(o.proxy);
    mSkipFailedBox->setChecked(o.skipFailed);
    mOthersBox->setValue(o.others.valid() ? o.others.text : "");
}

std::string Viewer::commandLine() const {
    if (!mProject)
        return std::string();
    const RemeshParams p = guiParams();
    const std::string ext = lower_extension(mProject->source);
    std::string out = mProject->output;
    if (out.empty()) {
        const std::string &src = mProject->source;
        const std::string stem = src.substr(0, src.size() - ext.size());
        out = stem + "_retopo" + (usd::is_usd_file(src) ? std::string(".usda") : ext);
    }
    std::string cmd = "InstantMeshes.exe " + quote_arg(mProject->source) + " -o " + quote_arg(out);
    if (p.rosy != 4 || p.posy != 4)
        cmd += " -r " + std::to_string(p.rosy) + " -p " + std::to_string(p.posy == 3 ? 6 : p.posy);
    if (!p.pure_quad && p.posy == 4)
        cmd += " -D";
    if (!p.extrinsic)
        cmd += " -i";
    if (p.crease_angle >= 0)
        cmd += " -c " + std::to_string((int) std::round(p.crease_angle));
    if (p.align_to_boundaries)
        cmd += " -b";
    if (p.smooth_iter != 2)
        cmd += " -S " + std::to_string(p.smooth_iter);
    if (p.deterministic)
        cmd += " -d";
    if (p.keep_border)
        cmd += " --keep-border";
    if (p.keep_shape)
        cmd += " --keep-shape";
    if (p.uv != RemeshParams::UVNone)
        cmd += std::string(" --uv ") + (p.uv == RemeshParams::UVTransfer ? "transfer" : "unwrap");
    if (mProxyBox->checked())
        cmd += " --proxy";
    if (mSkipFailedBox->checked())
        cmd += " --skip-failed";
    for (const ProjectObject &o : mProject->objects)
        if (o.target.valid())
            cmd += " -m " + quote_arg((o.rule.empty() ? o.mesh.path.substr(1) + "=" + o.target.text : o.rule));
    if (mProject->options.others.valid())
        cmd += " --others " + mProject->options.others.text;
    return cmd;
}

void Viewer::setSelectedTarget(bool clear) {
    if (!mProject || busy())
        return;
    if (mOutliner->selection().empty()) {
        new MessageDialog(this, MessageDialog::Type::Information, "Target", "Select meshes in the Outliner first.");
        return;
    }
    FaceTarget t;
    if (!clear) {
        try {
            t = parse_face_target(mObjectTargetBox->value());
        } catch (const std::exception &e) {
            new MessageDialog(this, MessageDialog::Type::Warning, "Target", e.what());
            return;
        }
        /* "2" is 2 faces: almost surely a percentage without its % */
        if (t.count > 0 && t.count < 100 && !mTargetAsked) {
            const std::string n = std::to_string(t.count);
            auto dlg = new MessageDialog(this, MessageDialog::Type::Question, "Target",
                                         n + " faces per mesh, or " + n + "% of their polygons?",
                                         n + "%", n + " faces", true);
            mAskingTarget = true;
            dlg->setCallback([this, n](int result) {
                mAskingTarget = false;
                if (result == 0)
                    mObjectTargetBox->setValue(n + "%");
                mTargetAsked = true;
                setSelectedTarget(false);
                mTargetAsked = false;
            });
            return;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mProjectLock);
        for (int i : mOutliner->selection()) {
            ProjectObject &o = mProject->objects[(size_t) i];
            if (mProject->unfit(o))
                continue;
            o.target = t;
            o.rule.clear();
            if (o.state == ObjectState::Done) {
                o.state = ObjectState::Stale;
                o.message = "its target changed";
            }
        }
    }
    setDirty();
    refreshOutliner();
}

void Viewer::processChecked() {
    /* not while a question about a target waits for its answer */
    if (!mProject || busy() || mAskingTarget)
        return;
    guiToOptions();
    std::vector<std::pair<int, FaceTarget>> work;
    {
        std::lock_guard<std::mutex> lock(mProjectLock);
        for (size_t i = 0; i < mProject->objects.size(); ++i) {
            const ProjectObject &o = mProject->objects[i];
            const FaceTarget t = mProject->target_of(o);
            if (o.checked && t.valid() && !mProject->unfit(o))
                work.emplace_back((int) i, t);
        }
        mWorkerErrors.clear();
        mWorkerCurrent.clear();
    }
    if (work.empty()) {
        new MessageDialog(this, MessageDialog::Type::Information, "Process",
                          "Check meshes in the Outliner that have a target: their own (Set target) or the "
                          "default one.");
        return;
    }
    if (mWorker.joinable())
        mWorker.join();
    mCancel = false;
    mWorkerDone = 0;
    mWorkerTotal = (int) work.size();
    mWorkerBusy = true;
    const RemeshParams params = mProject->options.params;
    Project *project = mProject.get();
    mWorker = std::thread([this, project, params, work] {
        for (const auto &w : work) {
            if (mCancel)
                break;
            std::string path;
            {
                std::lock_guard<std::mutex> lock(mProjectLock);
                path = project->objects[(size_t) w.first].mesh.path;
                mWorkerCurrent = path;
            }
            try {
                {
                    std::lock_guard<std::mutex> lock(mProjectLock);
                    if (project->reuse(project->objects[(size_t) w.first], w.second)) {
                        ++mWorkerDone;
                        continue;
                    }
                }
                ObjectResult r = project->compute(path, w.second, params);
                std::lock_guard<std::mutex> lock(mProjectLock);
                if (!Project::keep_input(project->objects[(size_t) w.first], r.report))
                    project->store(project->objects[(size_t) w.first], r.F, r.V, r.uvs);
            } catch (const std::exception &e) {
                std::lock_guard<std::mutex> lock(mProjectLock);
                ProjectObject &o = project->objects[(size_t) w.first];
                o.state = ObjectState::Failed;
                o.message = e.what();
                mWorkerErrors.push_back(base_name(path) + ": " + e.what());
            }
            ++mWorkerDone;
        }
        mWorkerBusy = false;
    });
    refreshOutliner();
}

void Viewer::cancelProcessing() {
    if (busy()) {
        mCancel = true;
        mBatchLabel->setCaption("Cancelling after the current mesh...");
    }
}

void Viewer::pollWorker() {
    if (!mBatchBar)
        return;
    if (busy()) {
        const int done = mWorkerDone, total = std::max(1, (int) mWorkerTotal);
        mBatchBar->setValue((float) done / total);
        std::string current;
        {
            std::lock_guard<std::mutex> lock(mProjectLock);
            current = mWorkerCurrent;
        }
        if (!mCancel)
            mBatchLabel->setCaption("Remeshing " + std::to_string(done + 1) + " / " + std::to_string(total) + ": " +
                                    base_name(current));
        if (done != mShownDone) {
            mShownDone = done;
            refreshOutliner();
        }
        if (!mCancelBtn->enabled() || mProcessBtn->enabled())
            refreshOutliner();
    } else if (mWorker.joinable()) {
        mWorker.join();
        mShownDone = -1;
        const int done = mWorkerDone;
        size_t failed;
        std::string first;
        {
            std::lock_guard<std::mutex> lock(mProjectLock);
            failed = mWorkerErrors.size();
            if (failed)
                first = mWorkerErrors.front();
        }
        mBatchBar->setValue(1.f);
        std::string caption = std::to_string(done - (int) failed) + " remeshed";
        if (failed)
            caption += ", " + std::to_string(failed) + " failed: " + first;
        if (mCancel)
            caption += ", cancelled";
        setDirty();
        refreshOutliner();
        if (done > (int) failed)
            showResults();
        mBatchLabel->setCaption(caption + (done > (int) failed ? "  (shown, \\: input / output)" : ""));
        mBatchLabel->setTooltip(caption);   /* the whole message, if it is longer than three lines */
    }
}

void Viewer::openObject(int index) {
    if (!mProject || busy() || index < 0 || index >= (int) mProject->objects.size())
        return;
    const ProjectObject &o = mProject->objects[(size_t) index];
    if (mProject->unfit(o)) {
        new MessageDialog(this, MessageDialog::Type::Information, "Open",
                          "\"" + o.mesh.path + "\" is" + mesh_flags(o.mesh) + ": it cannot be remeshed here.");
        return;
    }
    captureWork();
    MatrixXu F;
    MatrixXf V, N;
    uint64_t polygons = 0;
    mOperationStart = mLastProgressMessage = glfwGetTime();
    mProcessEvents = false;
    glfwMakeContextCurrent(nullptr);
    try {
        mPendingUVs.clear();
        mProject->scene().load(o.mesh.path, F, V, &polygons, &mPendingUVs);
    } catch (const std::exception &e) {
        glfwMakeContextCurrent(mGLFWWindow);
        mProcessEvents = true;
        new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
        return;
    }
    loadMesh(F, V, N, polygons, base_name(o.mesh.path), mCreaseBox->checked() ? mCreaseAngle : -1, -1, -1, -1,
             mOptimizer.rosy(), mOptimizer.posy(), 10);
    mOpenObject = index;
    const FaceTarget t = mProject->target_of(o);
    if (t.percent > 0)
        setTargetPercent(t.percent);
    restoreWork(index);
    refreshOutliner();
}

void Viewer::openWholeScene() {
    if (!mProject || busy())
        return;
    captureWork();
    mOpenObject = -1;
    loadInput(mProject->source, std::numeric_limits<Float>::infinity(), -1, -1, -1, mOptimizer.rosy(),
              mOptimizer.posy());
    refreshOutliner();
}

/* The UV checker's options: on the input only when it has UVs */
void Viewer::refreshUVChecker() {
    if (!mInputUVBox)
        return;
    const bool has = !mInputUVs.empty();
    mInputUVBox->setEnabled(has);
    if (!has)
        mInputUVBox->setChecked(false);
    mInputUVBox->setTooltip(has ? "UV set \"" + mInputUVs[0].name + "\" of the input"
                                : "The input has no UVs");
}

/* The input's triangles as loaded, each corner with its position, its
   smooth normal and its UV (the first set) */
void Viewer::uploadInputUVs() {
    mInputUVFaces = 0;
    if (mInputUVs.empty() || !mInputUVBox || !mInputUVBox->checked())
        return;
    const UVSet &set = mInputUVs[0];
    const MatrixXu &F = mInputF0;
    const MatrixXf &V = mInputV0;
    if (set.corners.size() != (size_t) F.size())
        return;
    MatrixXf N = MatrixXf::Zero(3, V.cols());
    for (std::ptrdiff_t f = 0; f < F.cols(); ++f) {
        const Vector3f a = V.col(F(0, f)), b = V.col(F(1, f)), c = V.col(F(2, f));
        const Vector3f n = (b - a).cross(c - a);   /* area weighted */
        for (int k = 0; k < 3; ++k)
            N.col(F(k, f)) += n;
    }
    MatrixXf P(3, F.size()), Nc(3, F.size()), T(2, F.size());
    MatrixXu I(3, F.cols());
    for (std::ptrdiff_t f = 0; f < F.cols(); ++f)
        for (int k = 0; k < 3; ++k) {
            const std::ptrdiff_t c = f * 3 + k;
            P.col(c) = V.col(F(k, f));
            const Float len = N.col(F(k, f)).norm();
            Nc.col(c) = len > 0 ? Vector3f(N.col(F(k, f)) / len) : Vector3f(0, 0, 1);
            T.col(c) = set.values.col(set.corners[(size_t) c]);
            I(k, f) = (uint32_t) c;
        }
    mInputUVShader.bind();
    mInputUVShader.uploadAttrib("position", P);
    mInputUVShader.uploadAttrib("normal", Nc);
    mInputUVShader.uploadAttrib("texcoord", T);
    mInputUVShader.uploadIndices(I);
    mInputUVFaces = (uint32_t) F.cols();
}

/* The output's UVs for the checker, as Export mesh > UVs makes them (None:
   transfer when the input has UVs, else unwrap; the choice is shown) */
bool Viewer::computeOutputUVs() {
    mUVExtracted.resize(2, 0);
    if (mF_extracted.size() == 0)
        return false;
    RemeshParams::UVMode mode = (RemeshParams::UVMode) mExportUVBox->selectedIndex();
    if (mode == RemeshParams::UVNone || (mode == RemeshParams::UVTransfer && mInputUVs.empty())) {
        mode = mInputUVs.empty() ? RemeshParams::UVUnwrap : RemeshParams::UVTransfer;
        mExportUVBox->setSelectedIndex((int) mode);
    }
    try {
        cout << "UV checker: " << (mode == RemeshParams::UVTransfer ? "transferring" : "unwrapping")
             << " the UVs of the output .." << endl;
        const std::vector<CornerUVs> uvs = new_mesh_uvs(mInputF0, mInputV0, mInputUVs, mF_extracted, mV_extracted,
                                                        mode, base_name(mFilename));
        if (!uvs.empty() && uvs[0].corners.cols() == mF_extracted.size())
            mUVExtracted = uvs[0].corners;
    } catch (const std::exception &e) {
        new MessageDialog(this, MessageDialog::Type::Warning, "UV checker", e.what());
    }
    return mUVExtracted.cols() > 0;
}

/* The checker (or the image loaded) on texture unit 0, repeating */
void Viewer::bindUVImage(SerializableGLShader &shader) {
    if (mUVImage < 0)
        mUVImage = nvgCreateImageMem(mNVGContext, NVG_IMAGE_REPEATX | NVG_IMAGE_REPEATY | NVG_IMAGE_GENERATE_MIPMAPS,
                                     uvchecker_png, (int) uvchecker_png_size);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, mUVImage >= 0 ? nvglImageHandleGL3(mNVGContext, mUVImage) : 0);
    shader.setUniform("tex", 0);
    shader.setUniform("textured", mUVImage >= 0 ? 1.0f : 0.0f);
    shader.setUniform("tiling", mUVTiling);
}

/* An image of the user's for the checker; empty: the checker */
void Viewer::loadUVImage(const std::string &file) {
    const int flags = NVG_IMAGE_REPEATX | NVG_IMAGE_REPEATY | NVG_IMAGE_GENERATE_MIPMAPS;
    const int image = file.empty() ? nvgCreateImageMem(mNVGContext, flags, uvchecker_png, (int) uvchecker_png_size)
                                   : nvgCreateImage(mNVGContext, file.c_str(), flags);
    if (image < 0) {
        new MessageDialog(this, MessageDialog::Type::Warning, "UV checker", "Cannot read \"" + file + "\".");
        return;
    }
    if (mUVImage >= 0)
        nvgDeleteImage(mNVGContext, mUVImage);
    mUVImage = image;
    mUVImageFile = file;
    repaint();
}

namespace {

/* The points of the meshes of a project that can be remeshed (world space),
   with their object index; one pass over the scene */
void for_each_mesh(Project &project, const std::function<void(int, const std::vector<Vector3f> &)> &f) {
    std::map<std::string, int> index;
    for (size_t i = 0; i < project.objects.size(); ++i)
        if (!project.unfit(project.objects[i]))
            index[project.objects[i].mesh.path] = (int) i;
    project.scene().mesh_points([&](const std::string &path, const std::vector<Vector3f> &points) {
        auto it = index.find(path);
        if (it != index.end())
            f(it->second, points);
    });
}

/* The mesh of a scene nearest to a point: a grid over the input vertices
   of its meshes (the whole scene view merges them) */
class NearestObject {
public:
    explicit NearestObject(Project &project) {
        for_each_mesh(project, [&](int object, const std::vector<Vector3f> &V) {
            for (const Vector3f &p : V) {
                points.push_back(Point { p, object });
                lo = lo.cwiseMin(p);
                hi = hi.cwiseMax(p);
            }
            ++meshes;
        });
        if (points.empty())
            throw std::runtime_error("the scene has no mesh that can be remeshed");
        cell = std::max((hi - lo).maxCoeff() / std::cbrt((Float) points.size()) * 2, (Float) 1e-6f);
        for (uint32_t k = 0; k < (uint32_t) points.size(); ++k) {
            const Eigen::Vector3i c = key(points[k].p);
            grid[std::make_tuple(c.x(), c.y(), c.z())].push_back(k);
        }
        const Eigen::Vector3i maxCell = key(hi);
        maxRing = std::max({ maxCell.x(), maxCell.y(), maxCell.z() }) + 1;
    }

    int operator()(const Vector3f &p) const {
        const Eigen::Vector3i c = key(p);
        Float best = std::numeric_limits<Float>::infinity();
        int object = points[0].object;
        for (int r = 0; r <= maxRing; ++r) {
            for (int x = c.x() - r; x <= c.x() + r; ++x)
                for (int y = c.y() - r; y <= c.y() + r; ++y)
                    for (int z = c.z() - r; z <= c.z() + r; ++z) {
                        if (std::max({ std::abs(x - c.x()), std::abs(y - c.y()), std::abs(z - c.z()) }) != r)
                            continue;
                        auto it = grid.find(std::make_tuple(x, y, z));
                        if (it == grid.end())
                            continue;
                        for (uint32_t k : it->second) {
                            const Float d = (points[k].p - p).squaredNorm();
                            if (d < best) {
                                best = d;
                                object = points[k].object;
                            }
                        }
                    }
            /* a ring further away cannot hold a nearer point */
            if (std::isfinite(best) && std::sqrt(best) <= r * cell)
                break;
        }
        return object;
    }

    size_t meshes = 0;

private:
    Eigen::Vector3i key(const Vector3f &p) const {
        const Vector3f q = (p - lo) / cell;
        return Eigen::Vector3i((int) std::floor(q.x()), (int) std::floor(q.y()), (int) std::floor(q.z()));
    }

    struct Point { Vector3f p; int object; };
    std::vector<Point> points;
    Vector3f lo = Vector3f::Constant(std::numeric_limits<Float>::infinity()), hi = -lo;
    Float cell = 1;
    int maxRing = 0;
    std::map<std::tuple<int, int, int>, std::vector<uint32_t>> grid;
};

} // namespace

/* The whole scene view merges the meshes: the mesh of each face, per
   connected part (the mesh whose points are exactly at a few of its
   vertices, by majority: the merge keeps the positions bit for bit).
   Built at the first need, until another mesh is loaded */
bool Viewer::faceObjects() {
    const MatrixXu &F = mRes.F();
    const MatrixXf &V = mRes.V();
    if (F.size() == 0)
        return false;
    if (mFaceObject.size() == (size_t) F.cols())
        return true;
    if (!mProject || busy() || mOpenObject >= 0 || mFilename != mProject->source)
        return false;
    struct Hash {
        size_t operator()(const Vector3f &p) const {
            const std::hash<float> h;
            return h(p.x()) ^ (h(p.y()) * 31) ^ (h(p.z()) * 1009);
        }
    };
    struct Equal {
        bool operator()(const Vector3f &a, const Vector3f &b) const { return a == b; }
    };
    std::unordered_map<Vector3f, std::vector<int>, Hash, Equal> owners;
    std::map<int, size_t> pointsOf;
    try {
        for_each_mesh(*mProject, [&](int object, const std::vector<Vector3f> &points) {
            pointsOf[object] += points.size();
            for (const Vector3f &p : points) {
                std::vector<int> &o = owners[p];
                if (o.empty() || o.back() != object)
                    o.push_back(object);
            }
        });
    } catch (const std::exception &e) {
        cout << "Selection: " << e.what() << endl;
        return false;
    }
    std::vector<uint32_t> parent((size_t) V.cols());
    for (uint32_t v = 0; v < (uint32_t) parent.size(); ++v)
        parent[v] = v;
    auto root = [&](uint32_t v) {
        while (parent[v] != v)
            v = parent[v] = parent[parent[v]];
        return v;
    };
    for (std::ptrdiff_t f = 0; f < F.cols(); ++f)
        for (int r = 1; r < F.rows(); ++r) {
            const uint32_t a = root(F(0, f)), b = root(F(r, f));
            if (a != b)
                parent[std::max(a, b)] = std::min(a, b);
        }
    /* the vertices of each part found among the points vote (a mesh may
       share a few positions with another: corners of a plane on a floor) */
    std::unordered_map<uint32_t, size_t> found;
    std::unordered_map<uint32_t, std::map<int, int>> votes;
    for (uint32_t v = 0; v < (uint32_t) V.cols(); ++v) {
        auto it = owners.find(V.col(v));
        if (it == owners.end())
            continue;   /* added by the subdivision */
        const uint32_t r = root(v);
        ++found[r];
        for (int object : it->second)
            ++votes[r][object];
    }
    std::unordered_map<uint32_t, int> objectOf;
    for (const auto &kv : votes) {
        /* the most votes; a tie: the mesh whose point count is nearest */
        const double n = (double) found[kv.first];
        int best = -1, count = 0;
        for (const auto &v : kv.second)
            if (v.second > count || (v.second == count && std::abs((double) pointsOf[v.first] - n) <
                                                          std::abs((double) pointsOf[best] - n))) {
                best = v.first;
                count = v.second;
            }
        objectOf[kv.first] = best;
    }
    mFaceObject.resize((size_t) F.cols());
    for (std::ptrdiff_t f = 0; f < F.cols(); ++f) {
        auto it = objectOf.find(root(F(0, f)));
        mFaceObject[(size_t) f] = it == objectOf.end() ? -1 : it->second;
    }
    return true;
}

void Viewer::refreshHighlight() {
    mHighlightStale = true;
    mHighlightAsked = glfwGetTime();
    repaint();
}

/* The faces of the meshes selected in the Outliner, whole scene view only
   (a mesh opened alone is the viewport) */
void Viewer::uploadHighlight() {
    mHighlightFaces = 0;
    if (!mProject || !mOutliner || mOpenObject >= 0 || mOutliner->selection().empty() || !faceObjects())
        return;
    const MatrixXu &F = mRes.F();
    const MatrixXf &V = mRes.V(), &N = mRes.N();
    const std::set<int> &selection = mOutliner->selection();
    std::vector<uint32_t> faces;
    for (std::ptrdiff_t f = 0; f < F.cols(); ++f)
        if (selection.count(mFaceObject[(size_t) f]))
            faces.push_back((uint32_t) f);
    if (faces.empty())
        return;
    /* slightly off the surface, along the normals */
    const Float lift = mMeshStats.mAverageEdgeLength * 0.05f;
    const bool normals = N.cols() == V.cols();
    MatrixXu indices(3, (std::ptrdiff_t) faces.size());
    MatrixXf position(3, (std::ptrdiff_t) faces.size() * 3);
    MatrixXu8 color(4, (std::ptrdiff_t) faces.size() * 3);
    for (size_t i = 0; i < faces.size(); ++i)
        for (int k = 0; k < 3; ++k) {
            const uint32_t v = F(k, faces[i]), j = (uint32_t) (3 * i + (size_t) k);
            position.col(j) = normals ? Vector3f(V.col(v) + N.col(v) * lift) : Vector3f(V.col(v));
            color.col(j) << (uint8_t) 0xFB, (uint8_t) 0x92, (uint8_t) 0x3C, (uint8_t) 0xFF;
            indices(k, (std::ptrdiff_t) i) = j;
        }
    mHighlightShader.bind();
    mHighlightShader.uploadAttrib("position", position);
    mHighlightShader.uploadAttrib("color", color);
    mHighlightShader.uploadIndices(indices);
    mHighlightFaces = (uint32_t) faces.size();
}

/* The mesh extracted from the whole scene (all meshes merged), split back
   into the meshes it came from: every face goes to the mesh of the input
   vertex nearest to its centre (a grid over the input vertices) */
void Viewer::splitViewportResult() {
    const NearestObject nearest(*mProject);

    /* faces per mesh, then each mesh with its own vertices */
    std::map<int, std::vector<std::ptrdiff_t>> facesOf;
    for (std::ptrdiff_t f = 0; f < mF_extracted.cols(); ++f) {
        Vector3f centre = Vector3f::Zero();
        for (int r = 0; r < mF_extracted.rows(); ++r)
            centre += mV_extracted.col(mF_extracted(r, f));
        facesOf[nearest(centre / (Float) mF_extracted.rows())].push_back(f);
    }
    const RemeshParams::UVMode uvMode = mProject->options.params.uv;
    std::string summary;
    for (const auto &kv : facesOf) {
        std::vector<int32_t> remap((size_t) mV_extracted.cols(), -1);
        MatrixXu F((std::ptrdiff_t) mF_extracted.rows(), (std::ptrdiff_t) kv.second.size());
        std::vector<Vector3f> verts;
        for (size_t k = 0; k < kv.second.size(); ++k)
            for (int r = 0; r < mF_extracted.rows(); ++r) {
                const uint32_t v = mF_extracted(r, kv.second[k]);
                if (remap[v] < 0) {
                    remap[v] = (int32_t) verts.size();
                    verts.push_back(mV_extracted.col(v));
                }
                F(r, (std::ptrdiff_t) k) = (uint32_t) remap[v];
            }
        MatrixXf V(3, (std::ptrdiff_t) verts.size());
        for (size_t k = 0; k < verts.size(); ++k)
            V.col((std::ptrdiff_t) k) = verts[k];
        ProjectObject &o = mProject->objects[(size_t) kv.first];
        const std::vector<CornerUVs> uvs = object_uvs(mProject->scene(), o.mesh.path, F, V, uvMode);
        std::lock_guard<std::mutex> lock(mProjectLock);
        mProject->store(o, F, V, uvs);
        o.message = "split from the whole scene extracted in the viewport";
    }
    mBatchLabel->setCaption("Whole scene result split into " + std::to_string(facesOf.size()) + " of " +
                            std::to_string(nearest.meshes) + " meshes: they are done (Write scene)");
}

void Viewer::useViewportResult() {
    if (!mProject || busy() || mF_extracted.size() == 0)
        return;
    if (mOpenObject < 0) {
        try {
            guiToOptions();
            splitViewportResult();
        } catch (const std::exception &e) {
            new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
            return;
        }
        setDirty();
        refreshOutliner();
        return;
    }
    try {
        guiToOptions();
        ProjectObject &o = mProject->objects[(size_t) mOpenObject];
        const std::vector<CornerUVs> uvs = object_uvs(mProject->scene(), o.mesh.path, mF_extracted, mV_extracted,
                                                      mProject->options.params.uv);
        std::lock_guard<std::mutex> lock(mProjectLock);
        mProject->store(o, mF_extracted, mV_extracted, uvs);
        o.message = "extracted in the viewport";
    } catch (const std::exception &e) {
        new MessageDialog(this, MessageDialog::Type::Warning, "Error", e.what());
        return;
    }
    mBatchLabel->setCaption("Result kept for " + base_name(mProject->objects[(size_t) mOpenObject].mesh.path));
    setDirty();
    refreshOutliner();
}

/* Work in progress of the open mesh: its brush strokes, kept per mesh in
   the project (WORK chunk): version, count, then per stroke its type and
   points (position, normal, face) */
void Viewer::captureWork() {
    if (!mProject || mOpenObject < 0)
        return;
    std::vector<uint8_t> b;
    auto put = [&](const void *data, size_t size) {
        b.insert(b.end(), (const uint8_t *) data, (const uint8_t *) data + size);
    };
    if (!mStrokes.empty()) {
        const uint32_t version = 1, count = (uint32_t) mStrokes.size();
        put(&version, 4);
        put(&count, 4);
        for (const auto &s : mStrokes) {
            const uint32_t type = s.first, n = (uint32_t) s.second.size();
            put(&type, 4);
            put(&n, 4);
            for (const CurvePoint &c : s.second) {
                put(c.p.data(), 12);
                put(c.n.data(), 12);
                put(&c.f, 4);
            }
        }
    }
    std::lock_guard<std::mutex> lock(mProjectLock);
    ProjectObject &o = mProject->objects[(size_t) mOpenObject];
    if (o.work != b) {
        o.work = b;
        mDirty = true;
    }
}

void Viewer::restoreWork(int index) {
    const std::vector<uint8_t> &b = mProject->objects[(size_t) index].work;
    if (b.size() < 8)
        return;
    size_t pos = 0;
    auto take = [&](void *out, size_t size) {
        if (size > b.size() - pos)
            throw std::runtime_error("truncated");
        memcpy(out, b.data() + pos, size);
        pos += size;
    };
    try {
        uint32_t version, count;
        take(&version, 4);
        take(&count, 4);
        std::vector<std::pair<uint32_t, std::vector<CurvePoint>>> strokes;
        for (uint32_t i = 0; i < count && version == 1; ++i) {
            uint32_t type, n;
            take(&type, 4);
            take(&n, 4);
            std::vector<CurvePoint> curve(n);
            for (CurvePoint &c : curve) {
                take(c.p.data(), 12);
                take(c.n.data(), 12);
                take(&c.f, 4);
                if (c.f >= (uint32_t) mRes.F().cols())
                    throw std::runtime_error("the mesh changed");
            }
            if (n >= 2)
                strokes.emplace_back(type, curve);
        }
        mStrokes = strokes;
        refreshStrokes();
        mBatchLabel->setCaption(std::to_string(strokes.size()) + " stroke(s) restored: Solve to apply them");
    } catch (const std::exception &) {
        mBatchLabel->setCaption("The strokes saved for this mesh no longer match it");
    }
}
