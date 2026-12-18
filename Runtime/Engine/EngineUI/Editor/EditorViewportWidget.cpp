#include "Core/Containers/StaticArray.h"
#include "Core/Math/Math.h"
#include "Core/Misc/ConsoleManager.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Templates/CString.h"
#include "Application/Application.h"
#include "CoreApplication/PlatformInterface/AnalogDeadzones.h"
#include "RHI/RHIResources.h" 
#include "Engine/Engine.h" 
#include "Engine/EditorEngine.h"
#include "Engine/EngineUI/Editor/EditorGuizmo.h" 
#include "Engine/EngineUI/Editor/EditorCameraController.h"
#include "Engine/EngineUI/Editor/EditorViewportWidget.h" 
#include "Engine/EngineUI/Editor/EditorHelpers.h"
#include "Engine/EngineUI/Editor/EditorActorFactory.h"
#include "Engine/World/Components/CameraComponent.h"
#include "Engine/World/SceneViewport.h"
#include "Engine/World/World.h"
#include "RendererCore/Interfaces/IRendererModule.h" 
#include "ImGuiPlugin/ImGuiCore.h" 
#include "ImGuiPlugin/ImGuiRenderer.h" 

static TAutoConsoleVariable<bool> CVarDrawFps(
    TEXT("Engine.DrawFps"),
    TEXT("Enable FPS counter in the viewport corner"),
    false,
    EConsoleVariableFlags::Default);

constexpr float SPEED_OVERLAY_HOLD_TIME = 0.9f;
constexpr float SPEED_OVERLAY_FADE_TIME = 0.35f;

constexpr const CHAR_T* VIEWPORT_CONTEXT_MENU_ID = TEXT("ViewportContextMenu");

FEditorViewportWidget::FEditorViewportWidget(FEditorEngine* InEditorEngine)
    : EditorEngine(InEditorEngine)
    , CameraController(MakeUniquePtr<FEditorCameraController>())
    , HostViewport()
    , CachedViewportSize(0, 0)
    , CachedImageMin(0.0f, 0.0f)
    , CachedImageSize(0.0f, 0.0f)
    , CachedImageDrawList(nullptr)
    , ViewportImage()
    , ImGuiDelegateHandle()
    , bVisible(true)
    , bViewportInputActive(false)
    , bMouseLookActive(false)
    , bRawLookActive(false)
    , bCursorWasVisible(true)
    , MouseLookRestorePosition()
    , MarqueeStartPos()
    , bPickArmed(false)
    , bMarqueeActive(false)
    , bMarqueeAdditive(false)
    , PendingCameraInput()
    , SpeedOverlayTimer(0.0f)
    , bRightMousePressedOnImage(false)
    , RightMouseDragDistance(0.0f)
    , ContextMenuPickRequestId(0)
    , ContextMenuNdc(0.0f, 0.0f)
    , ContextMenuViewProjectionInverse()
    , ContextMenuLocation(0.0f, 0.0f, 0.0f)
    , ContextMenuActor(nullptr)
    , DebugView(FSceneRenderView::EDebugView::None)
    , SecondaryDebugView(FSceneRenderView::EDebugView::None)
    , DebugViewChannelMask(FSceneRenderView::EDebugViewChannel::All)
    , GizmoPlacement(EGizmoPlacement::Center)
    , GizmoOrientation(EditorGuizmo::EMode::World)
    , GizmoOperation(EditorGuizmo::EOperation::Translate)
    , CachedMaxDebugLabelWidth(0.0f)
    , CachedDebugLabelFont(nullptr)
    , CachedDebugLabelFontSize(0.0f)
{
    CHECK(EditorEngine != nullptr);

    if (const TSharedPtr<FSceneViewport> SceneViewport = EditorEngine->GetSceneViewport())
    {
        SceneViewport->SetPlayerInputEnabled(false);
    }

    if (IImguiPlugin::IsEnabled())
    {
        ImGuiDelegateHandle = IImguiPlugin::Get().AddDrawDelegate(FImGuiDelegate::CreateRaw(this, &FEditorViewportWidget::Draw));
        CHECK(ImGuiDelegateHandle.IsValid());
    }
}

FEditorViewportWidget::~FEditorViewportWidget()
{
    EndMouseLook();

    if (IImguiPlugin::IsEnabled())
    {
        IImguiPlugin::Get().RemoveDrawDelegate(ImGuiDelegateHandle);
    }
}

void FEditorViewportWidget::Draw()
{
    TRACE_SCOPE(TEXT("Viewport"));

    PendingCameraInput = FEditorCameraInputState();

    HandlePlayShortcuts();
    DrawViewportWindow();
    UpdateCamera(ImGui::GetIO().DeltaTime);
}

void FEditorViewportWidget::HandlePlayShortcuts()
{
    if (!EditorEngine || ImGui::GetIO().WantTextInput)
    {
        return;
    }

#if PLATFORM_MACOS
    constexpr ImGuiKeyChord PlayChord = ImGuiMod_Super | ImGuiKey_P;
#else
    constexpr ImGuiKeyChord PlayChord = ImGuiMod_Ctrl | ImGuiKey_P;
#endif

    if (ImGui::IsKeyChordPressed(PlayChord, ImGuiInputFlags_RouteGlobal))
    {
        TogglePlay();
    }
}

void FEditorViewportWidget::TogglePlay()
{
    if (!EditorEngine)
    {
        return;
    }

    if (EditorEngine->IsEditing())
    {
        // Two owners of relative mouse mode would fight over it, and the editor's would win the restore on release
        EndMouseLook();

        EditorEngine->StartPlay();
    }
    else
    {
        EditorEngine->StopPlay();
    }
}

void FEditorViewportWidget::DrawViewportWindow()
{
    CachedImageDrawList = nullptr;

    if (!bVisible)
    {
        EndMouseLook();
        return;
    }

    if (FApplication::IsInitialized() && HostViewport)
    {
        bViewportInputActive = FApplication::Get().GetFocusElementLeaf() == HostViewport;
    }
    else
    {
        bViewportInputActive = false;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

    const ImGuiWindowFlags ViewportFlags =
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse;

    if (EditorWidgets::BeginEditorWindow(TEXT("Viewport"), &bVisible, ViewportFlags))
    {
        const bool bAnyMouseClick =
            ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
            ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
            ImGui::IsMouseClicked(ImGuiMouseButton_Middle);

        const bool bViewportWindowHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows);
        if (bViewportInputActive && bAnyMouseClick && !bViewportWindowHovered)
        {
            if (FApplication::IsInitialized())
            {
                FApplication::Get().SetFocusElement(nullptr);
            }

            bViewportInputActive = false;
        }

        // ---------------------------------------------------------------------
        // Viewport toolbar
        // ---------------------------------------------------------------------

        {
            const ImGuiWindowFlags ToolbarFlags =
                ImGuiWindowFlags_NoScrollbar |
                ImGuiWindowFlags_NoScrollWithMouse;

            const float ButtonHeight  = ImGui::GetFontSize() + 8.0f;
            const float ToolbarHeight = ButtonHeight + 12.0f;

            const ImVec4 ToolbarBg = ImVec4(36.0f / 255.0f, 36.0f / 255.0f, 36.0f / 255.0f, 1.0f);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ToolbarBg);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

            if (ImGui::BeginChild("##ViewportToolbar", ImVec2(0.0f, ToolbarHeight), ImGuiChildFlags_None, ToolbarFlags))
            {
                struct FDebugItem
                {
                    const CHAR_T* Label;
                    FSceneRenderView::EDebugView View;
                };

                static const FDebugItem BaseViewItems[] =
                {
                    { TEXT("Lit"),                FSceneRenderView::EDebugView::None },
                    { TEXT("Shadow Mask"),        FSceneRenderView::EDebugView::ShadowMask },
                    { TEXT("GBuffer: Albedo"),    FSceneRenderView::EDebugView::GBufferAlbedo },
                    { TEXT("GBuffer: Normal"),    FSceneRenderView::EDebugView::GBufferNormal },
                    { TEXT("GBuffer: Material"),  FSceneRenderView::EDebugView::GBufferMaterial },
                    { TEXT("GBuffer: Velocity"),  FSceneRenderView::EDebugView::GBufferVelocity },
                    { TEXT("SSAO"),               FSceneRenderView::EDebugView::SSAO },
                    { TEXT("Depth"),              FSceneRenderView::EDebugView::Depth },
                };

                static const FDebugItem ShadowDebugItems[] =
                {
                    { TEXT("CSM Cascades (2x2)"),   FSceneRenderView::EDebugView::ShadowCascades },
                    { TEXT("CSM Cascade Index"),    FSceneRenderView::EDebugView::ShadowCascadeIndex },
                    { TEXT("CSM Cascade Overlay"),  FSceneRenderView::EDebugView::ShadowCascadeOverlay },
                };

                static const FDebugItem RayTracingDebugItems[] =
                {
                    { TEXT("Reflections Radiance"),        FSceneRenderView::EDebugView::RayTracingReflectionsRaw },
                    { TEXT("Reflections Temporal Filter"), FSceneRenderView::EDebugView::RayTracingReflectionsTemporal },
                    { TEXT("Reflections Spatial Filter"),  FSceneRenderView::EDebugView::RayTracingReflectionsSpatial },
                    { TEXT("Reflections Variance"),        FSceneRenderView::EDebugView::RayTracingReflectionsVariance },
                    { TEXT("Reflections History Length"),  FSceneRenderView::EDebugView::RayTracingReflectionsHistory },
                    { TEXT("Geometry Debug"),              FSceneRenderView::EDebugView::RayTracingPrimaryID },
                    { TEXT("Opacity Micromaps"),           FSceneRenderView::EDebugView::RayTracingOpacityMicromaps },
                };

                const auto FindDebugLabel = [&](FSceneRenderView::EDebugView InView) -> const CHAR_T*
                {
                    for (const FDebugItem& Item : BaseViewItems)
                    {
                        if (Item.View == InView)
                        {
                            return Item.Label;
                        }
                    }

                    for (const FDebugItem& Item : ShadowDebugItems)
                    {
                        if (Item.View == InView)
                        {
                            return Item.Label;
                        }
                    }

                    for (const FDebugItem& Item : RayTracingDebugItems)
                    {
                        if (Item.View == InView)
                        {
                            return Item.Label;
                        }
                    }

                    return TEXT("Lit");
                };

                const float LabelGapFromCircle = 16.0f;

                const auto DrawRadioMenuItem = [&](const CHAR_T* Label, bool bSelected, bool bEnabled, bool bCloseOnSelect, bool* OutHovered) -> bool
                {
                    const float PaddingY    = 4.0f;
                    const float RowHeight   = ImGui::GetFontSize() + PaddingY * 2.0f;
                    const float RowWidth    = ImGui::GetContentRegionAvail().x;
                    const float MenuIndentX = 20.0f;

                    ImGui::PushID(StringCast<ANSICHAR>(Label).Get());

                    if (!bEnabled)
                    {
                        ImGui::BeginDisabled();
                    }

                    const ImGuiSelectableFlags Flags =
                        ImGuiSelectableFlags_SpanAvailWidth |
                        ImGuiSelectableFlags_NoPadWithHalfSpacing;

                    const bool bPressed = ImGui::Selectable("##row", false, Flags, ImVec2(RowWidth, RowHeight));
                    const bool bHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                    const bool bActive  = ImGui::IsItemActive();

                    if (OutHovered)
                    {
                        *OutHovered = bHovered;
                    }

                    const ImVec2 RectMin = ImGui::GetItemRectMin();
                    const ImVec2 RectMax = ImGui::GetItemRectMax();

                    ImDrawList* DrawList = ImGui::GetWindowDrawList();

                    ImU32 Background = ImGui::GetColorU32(ImGuiCol_Header);
                    if (bActive)
                    {
                        Background = ImGui::GetColorU32(ImGuiCol_HeaderActive);
                    }
                    else if (bHovered)
                    {
                        Background = ImGui::GetColorU32(ImGuiCol_HeaderHovered);
                    }

                    DrawList->AddRectFilled(RectMin, RectMax, Background, 0.0f);

                    const float CircleX = RectMin.x + MenuIndentX + 6.0f;
                    const float CircleY = RectMin.y + RowHeight * 0.5f;

                    const ImU32 SelectedColor   = IM_COL32(255, 255, 255, 255);
                    const ImU32 UnselectedColor = IM_COL32(15, 15, 15, 255);

                    if (bSelected)
                    {
                        DrawList->AddCircleFilled(ImVec2(CircleX, CircleY), 4.5f, SelectedColor);
                        DrawList->AddCircle(ImVec2(CircleX, CircleY), 5.5f, SelectedColor, 0, 1.0f);
                    }
                    else
                    {
                        DrawList->AddCircleFilled(ImVec2(CircleX, CircleY), 4.5f, UnselectedColor);
                    }

                    const ImVec2 LabelSize = ImGui::CalcTextSize(StringCast<ANSICHAR>(Label).Get());

                    const float LabelX = CircleX + LabelGapFromCircle;
                    const float LabelY = RectMin.y + (RowHeight - LabelSize.y) * 0.5f;

                    DrawList->AddText(ImVec2(LabelX, LabelY), ImGui::GetColorU32(ImGuiCol_Text), StringCast<ANSICHAR>(Label).Get());

                    if (!bEnabled)
                    {
                        ImGui::EndDisabled();
                    }

                    ImGui::PopID();

                    if (bPressed && bEnabled && bCloseOnSelect)
                    {
                        ImGui::CloseCurrentPopup();
                    }

                    return bPressed && bEnabled;
                };

                const CHAR_T* CurrentLabel = FindDebugLabel(DebugView);
                TStaticArray<CHAR_T, 128> MenuLabel{};

                const float ArrowIconSize  = EditorStyleVars::ButtonArrowSize;
                const float TextArrowGap   = EditorStyleVars::ButtonContentGap;
                const float MaxButtonWidth = 128.0f;
                const float RightPadding   = 12.0f;

                if (CachedDebugLabelFont != ImGui::GetFont() || CachedDebugLabelFontSize != ImGui::GetFontSize())
                {
                    CachedMaxDebugLabelWidth = 0.0f;

                    for (const FDebugItem& Item : BaseViewItems)
                    {
                        CachedMaxDebugLabelWidth = Math::Max(CachedMaxDebugLabelWidth, ImGui::CalcTextSize(StringCast<ANSICHAR>(Item.Label).Get()).x);
                    }

                    for (const FDebugItem& Item : ShadowDebugItems)
                    {
                        CachedMaxDebugLabelWidth = Math::Max(CachedMaxDebugLabelWidth, ImGui::CalcTextSize(StringCast<ANSICHAR>(Item.Label).Get()).x);
                    }

                    for (const FDebugItem& Item : RayTracingDebugItems)
                    {
                        CachedMaxDebugLabelWidth = Math::Max(CachedMaxDebugLabelWidth, ImGui::CalcTextSize(StringCast<ANSICHAR>(Item.Label).Get()).x);
                    }

                    CachedDebugLabelFont     = ImGui::GetFont();
                    CachedDebugLabelFontSize = ImGui::GetFontSize();
                }

                const float MaxLabelWidth = CachedMaxDebugLabelWidth;

                const float PaddingX           = EditorStyleVars::ButtonPaddingX;
                const float DesiredButtonWidth = MaxLabelWidth + TextArrowGap + ArrowIconSize + PaddingX * 2.0f;
                const float ButtonWidth        = Math::Min(DesiredButtonWidth, MaxButtonWidth);
                const float MaxTextWidth       = Math::Max(0.0f, ButtonWidth - (PaddingX * 2.0f + TextArrowGap + ArrowIconSize));

                const auto BuildClampedLabel = [&](const CHAR_T* InLabel, float MaxWidth, TStaticArray<CHAR_T, 128>& OutBuffer) -> const CHAR_T*
                {
                    if (!InLabel)
                    {
                        OutBuffer[0] = '\0';
                        return OutBuffer.Data();
                    }

                    const TStringConversion<ANSICHAR, CHAR_T> Utf8Label = StringCast<ANSICHAR>(InLabel);
                    if (ImGui::CalcTextSize(Utf8Label.Get()).x <= MaxWidth)
                    {
                        CString::Snprintf(OutBuffer.Data(), static_cast<int32>(OutBuffer.Size()), TEXT("%s"), InLabel);
                        return OutBuffer.Data();
                    }

                    const float EllipsisW = ImGui::CalcTextSize("...").x;
                    const float Budget    = Math::Max(0.0f, MaxWidth - EllipsisW);

                    const ANSICHAR* LabelStart = Utf8Label.Get();
                    const ANSICHAR* LabelEnd   = LabelStart + Utf8Label.Length();
                    const ANSICHAR* Remaining  = nullptr;

                    ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize(), Budget, 0.0f, LabelStart, LabelEnd, &Remaining);

                    const int32 Count = Remaining ? static_cast<int32>(Remaining - LabelStart) : 0;

                    if (Count <= 0)
                    {
                        OutBuffer[0] = '\0';
                        return OutBuffer.Data();
                    }

                    const TStringConversion<CHAR_T, ANSICHAR> Fitted = StringCast<CHAR_T>(LabelStart, Count);

                    const int32 MaxCopy = Math::Min<int32>(Fitted.Length(), static_cast<int32>(OutBuffer.Size()) - 4);
                    for (int32 i = 0; i < MaxCopy; ++i)
                    {
                        OutBuffer[i] = Fitted.Get()[i];
                    }

                    OutBuffer[MaxCopy] = '\0';
                    CString::Strcat(OutBuffer.Data(), TEXT("..."));

                    return OutBuffer.Data();
                };

                const CHAR_T* MenuLabelText = BuildClampedLabel(CurrentLabel, MaxTextWidth, MenuLabel);

                const ImVec2 ChildPos               = ImGui::GetWindowPos();
                const ImVec2 ContentMin             = ImGui::GetWindowContentRegionMin();
                const ImVec2 ContentMax             = ImGui::GetWindowContentRegionMax();
                const float  ContentWidth           = ContentMax.x - ContentMin.x;
                const float  TranslationButtonWidth = 76.0f;
                const float  RotateButtonWidth      = 56.0f;
                const float  ScaleButtonWidth       = 52.0f;
                const float  PlacementButtonWidth   = 56.0f;
                const float  OrientationButtonWidth = 52.0f;
                const float  CameraButtonWidth      = 118.0f;
                const float  PlayButtonWidth        = 52.0f;
                const float  PauseButtonWidth       = 56.0f;
                const float  ToolbarControlGap      = 8.0f;
                const float  LeftPadding            = 12.0f;
                const float  ViewModeCursorX        = ContentMin.x + Math::Max(0.0f, ContentWidth - ButtonWidth - RightPadding);
                const float  CameraCursorX          = ViewModeCursorX - ToolbarControlGap - CameraButtonWidth;
                const float  CursorY                = ContentMin.y + 6.0f;

                const float  GizmoGroupWidth = LeftPadding + TranslationButtonWidth + RotateButtonWidth + ScaleButtonWidth
                    + ToolbarControlGap + (PlacementButtonWidth * 2.0f)
                    + ToolbarControlGap + (OrientationButtonWidth * 2.0f);

                const float  TransportWidth   = PlayButtonWidth + PauseButtonWidth;
                const float  TransportMinX    = ContentMin.x + GizmoGroupWidth + ToolbarControlGap;
                const float  TransportMaxX    = CameraCursorX - ToolbarControlGap - TransportWidth;
                const float  TransportCursorX = Math::Clamp(ContentMin.x + (ContentWidth - TransportWidth) * 0.5f, TransportMinX, TransportMaxX);
                const bool   bTransportFits   = TransportMinX <= TransportMaxX;

                ImGui::SetCursorScreenPos(ImVec2(ChildPos.x + ContentMin.x + LeftPadding, ChildPos.y + CursorY));

                const CHAR_T* CameraMenuPopupId     = TEXT("##ViewportCameraMenu");
                const CHAR_T* ViewMenuPopupId       = TEXT("##ViewportViewModeMenu");
                const CHAR_T* ShadowMenuPopupId     = TEXT("##ViewportShadowMenu");
                const CHAR_T* RayTracingMenuPopupId = TEXT("##ViewportRayTracingMenu");
                const CHAR_T* SecondaryMenuPopupId  = TEXT("##ViewportSecondaryMenu");

                const ImGuiPopupFlags PopupQueryFlags = ImGuiPopupFlags_AnyPopupLevel;

                // A submenu is only ever open while the View menu that hosts it is, so it needs no term of its own
                const bool bCameraPopupOpen = ImGui::IsPopupOpen(ImGui::GetID(StringCast<ANSICHAR>(CameraMenuPopupId).Get()), PopupQueryFlags);
                const bool bViewPopupOpen   = ImGui::IsPopupOpen(ImGui::GetID(StringCast<ANSICHAR>(ViewMenuPopupId).Get()), PopupQueryFlags);
                const bool bAnyPopupOpen    = bCameraPopupOpen || bViewPopupOpen;

                FPopupAnchor CameraMenuAnchor;
                FPopupAnchor ViewMenuAnchor;
                if (EditorWidgets::DrawButton(TEXT("Translation##GizmoOperationTranslation"), ImVec2(TranslationButtonWidth, ButtonHeight), GizmoOperation == EditorGuizmo::EOperation::Translate, ImDrawFlags_RoundCornersLeft))
                {
                    GizmoOperation = EditorGuizmo::EOperation::Translate;
                }

                ImGui::SameLine(0.0f, 0.0f);
                if (EditorWidgets::DrawButton(TEXT("Rotate##GizmoOperationRotate"), ImVec2(RotateButtonWidth, ButtonHeight), GizmoOperation == EditorGuizmo::EOperation::Rotate, ImDrawFlags_RoundCornersNone))
                {
                    GizmoOperation = EditorGuizmo::EOperation::Rotate;
                }

                ImGui::SameLine(0.0f, 0.0f);
                if (EditorWidgets::DrawButton(TEXT("Scale##GizmoOperationScale"), ImVec2(ScaleButtonWidth, ButtonHeight), GizmoOperation == EditorGuizmo::EOperation::Scale, ImDrawFlags_RoundCornersRight))
                {
                    GizmoOperation = EditorGuizmo::EOperation::Scale;
                }

                ImGui::SameLine(0.0f, ToolbarControlGap);
                if (EditorWidgets::DrawButton(TEXT("Center##GizmoPlacementCenter"), ImVec2(PlacementButtonWidth, ButtonHeight), GizmoPlacement == EGizmoPlacement::Center, ImDrawFlags_RoundCornersLeft))
                {
                    GizmoPlacement = EGizmoPlacement::Center;
                }

                ImGui::SameLine(0.0f, 0.0f);
                if (EditorWidgets::DrawButton(TEXT("Pivot##GizmoPlacementPivot"), ImVec2(PlacementButtonWidth, ButtonHeight), GizmoPlacement == EGizmoPlacement::Pivot, ImDrawFlags_RoundCornersRight))
                {
                    GizmoPlacement = EGizmoPlacement::Pivot;
                }

                ImGui::SameLine(0.0f, ToolbarControlGap);
                if (EditorWidgets::DrawButton(TEXT("Local##GizmoOrientationLocal"), ImVec2(OrientationButtonWidth, ButtonHeight), GizmoOrientation == EditorGuizmo::EMode::Local, ImDrawFlags_RoundCornersLeft))
                {
                    GizmoOrientation = EditorGuizmo::EMode::Local;
                }

                ImGui::SameLine(0.0f, 0.0f);
                if (EditorWidgets::DrawButton(TEXT("World##GizmoOrientationWorld"), ImVec2(OrientationButtonWidth, ButtonHeight), GizmoOrientation == EditorGuizmo::EMode::World, ImDrawFlags_RoundCornersRight))
                {
                    GizmoOrientation = EditorGuizmo::EMode::World;
                }

                const bool bIsPlaying = EditorEngine && !EditorEngine->IsEditing();
                const bool bIsPaused  = EditorEngine && EditorEngine->IsPaused();

                if (bTransportFits)
                {
                    ImGui::SetCursorScreenPos(ImVec2(ChildPos.x + TransportCursorX, ChildPos.y + CursorY));

                    // A triple hash keeps the identifier stable while the label flips between Play and Stop
                    const CHAR_T* PlayLabel = bIsPlaying ? TEXT("Stop###PlayToggle") : TEXT("Play###PlayToggle");
                    if (EditorWidgets::DrawButton(PlayLabel, ImVec2(PlayButtonWidth, ButtonHeight), bIsPlaying, ImDrawFlags_RoundCornersLeft) && EditorEngine)
                    {
                        TogglePlay();
                    }

                    ImGui::SameLine(0.0f, 0.0f);

                    // There is nothing to pause until the game is running
                    if (!bIsPlaying)
                    {
                        ImGui::BeginDisabled();
                    }

                    if (EditorWidgets::DrawButton(TEXT("Pause##PauseToggle"), ImVec2(PauseButtonWidth, ButtonHeight), bIsPaused, ImDrawFlags_RoundCornersRight) && bIsPlaying)
                    {
                        EditorEngine->TogglePause();
                    }

                    if (!bIsPlaying)
                    {
                        ImGui::EndDisabled();
                    }
                }

                ImGui::SetCursorScreenPos(ImVec2(ChildPos.x + CameraCursorX, ChildPos.y + CursorY));

                bool bCameraHovered = false;
                const bool bCameraPressed = EditorWidgets::DrawDropdownButton(
                    TEXT("##ViewportCameraButton"),
                    TEXT("Camera"),
                    ImVec2(CameraButtonWidth, ButtonHeight),
                    bCameraPopupOpen,
                    CameraMenuAnchor,
                    bCameraHovered);

                if (bCameraPressed || (bAnyPopupOpen && bCameraHovered))
                {
                    ImGui::OpenPopup(StringCast<ANSICHAR>(CameraMenuPopupId).Get());
                    CameraMenuAnchor.bRequestPosition = true;
                }

                if (EditorWidgets::BeginMenuPopup(CameraMenuPopupId, CameraMenuAnchor, 280.0f))
                {
                    FEditorCameraController* Controller = CameraController.Get();

                    if (Controller)
                    {
                        EditorWidgets::MenuLabeledSeparator(TEXT("NAVIGATION"));

                        float MoveSpeed = Controller->GetMoveSpeed();
                        if (EditorWidgets::MenuSliderFloat(TEXT("Move Speed"), MoveSpeed, FEditorCameraController::MinMoveSpeed, FEditorCameraController::MaxMoveSpeed, TEXT("%.1f")))
                        {
                            Controller->SetMoveSpeed(MoveSpeed);
                        }

                        float RotationSpeed = Controller->GetRotationSpeed();
                        if (EditorWidgets::MenuSliderFloat(TEXT("Rotation Speed"), RotationSpeed, 1.0f, 360.0f, TEXT("%.0f")))
                        {
                            Controller->SetRotationSpeed(RotationSpeed);
                        }

                        float MouseSensitivity = Controller->GetMouseSensitivity();
                        if (EditorWidgets::MenuSliderFloat(TEXT("Mouse Sensitivity"), MouseSensitivity, 0.01f, 2.0f, TEXT("%.2f")))
                        {
                            Controller->SetMouseSensitivity(MouseSensitivity);
                        }

                        float PanSpeed = Controller->GetPanSpeed();
                        if (EditorWidgets::MenuSliderFloat(TEXT("Pan Speed"), PanSpeed, 0.0002f, 0.02f, TEXT("%.4f")))
                        {
                            Controller->SetPanSpeed(PanSpeed);
                        }

                        EditorWidgets::MenuLabeledSeparator(TEXT("LENS"));

                        float FieldOfView = Controller->GetFieldOfView();
                        if (EditorWidgets::MenuSliderFloat(TEXT("Field of View"), FieldOfView, 30.0f, 120.0f, TEXT("%.0f deg")))
                        {
                            Controller->SetFieldOfView(FieldOfView);
                        }

                        float NearPlane = Controller->GetNearPlane();
                        if (EditorWidgets::MenuDragFloat(TEXT("Near Plane"), NearPlane, 0.001f, 0.001f, 10.0f, TEXT("%.3f")))
                        {
                            Controller->SetNearPlane(NearPlane);
                        }

                        float FarPlane = Controller->GetFarPlane();
                        if (EditorWidgets::MenuDragFloat(TEXT("Far Plane"), FarPlane, 1.0f, 1.0f, 100000.0f, TEXT("%.1f")))
                        {
                            Controller->SetFarPlane(FarPlane);
                        }

                        EditorWidgets::MenuLabeledSeparator(TEXT("ACTIONS"));

                        if (EditorWidgets::MenuItem(TEXT("Reset Camera"), TEXT("R")))
                        {
                            Controller->Reset();
                        }

                        FActor* SelectedActor = EditorEngine ? EditorEngine->GetSelectedActor() : nullptr;
                        if (EditorWidgets::MenuItem(TEXT("Focus Selected"), TEXT("F"), false, SelectedActor != nullptr))
                        {
                            Controller->FocusOn(SelectedActor);
                        }

                        if (EditorWidgets::MenuItem(TEXT("Attach To Selected"), nullptr, false, SelectedActor != nullptr))
                        {
                            Controller->AttachTo(SelectedActor);
                        }

                        if (EditorWidgets::MenuItem(TEXT("Detach"), nullptr, false, Controller->IsAttached()))
                        {
                            Controller->Detach();
                        }

                        EditorWidgets::MenuLabeledSeparator(TEXT("CONTROLS"));

                        EditorWidgets::MenuItem(TEXT("Look"), TEXT("RMB Drag"), false, false);
                        EditorWidgets::MenuItem(TEXT("Fly"), TEXT("RMB + WASDQE"), false, false);
                        EditorWidgets::MenuItem(TEXT("Boost"), TEXT("Shift"), false, false);
                        EditorWidgets::MenuItem(TEXT("Zoom"), TEXT("Shift + Wheel"), false, false);
                        EditorWidgets::MenuItem(TEXT("Fly Speed"), TEXT("Alt + Wheel"), false, false);
                        EditorWidgets::MenuItem(TEXT("Orbit"), TEXT("Alt + LMB"), false, false);
                        EditorWidgets::MenuItem(TEXT("Dolly"), TEXT("Alt + RMB"), false, false);
                    #if PLATFORM_MACOS
                        EditorWidgets::MenuItem(TEXT("Pan"), TEXT("Alt + MMB / Alt + Cmd + LMB"), false, false);
                    #else
                        EditorWidgets::MenuItem(TEXT("Pan"), TEXT("Alt + MMB"), false, false);
                    #endif
                    }

                    EditorWidgets::EndMenuPopup();
                }

                ImGui::SetCursorScreenPos(ImVec2(ChildPos.x + ViewModeCursorX, ChildPos.y + CursorY));

                bool bViewHovered = false;

                const bool bViewPressed = EditorWidgets::DrawDropdownButton(
                    TEXT("##ViewportViewModeButton"),
                    MenuLabelText,
                    ImVec2(ButtonWidth, ButtonHeight),
                    bViewPopupOpen,
                    ViewMenuAnchor,
                    bViewHovered);
                if (bViewPressed || (bAnyPopupOpen && bViewHovered))
                {
                    ImGui::OpenPopup(StringCast<ANSICHAR>(ViewMenuPopupId).Get());
                    ViewMenuAnchor.bRequestPosition = true;
                }

                if (EditorWidgets::BeginMenuPopup(ViewMenuPopupId, ViewMenuAnchor, 240.0f))
                {
                    EditorWidgets::MenuLabeledSeparator(TEXT("VIEW MODE"));

                    bool bRequestClosePopup = false;

                    for (const FDebugItem& Item : BaseViewItems)
                    {
                        if (DrawRadioMenuItem(Item.Label, DebugView == Item.View, true, false, nullptr))
                        {
                            DebugView          = Item.View;
                            bRequestClosePopup = true;
                        }
                    }

                    {
                        FSubMenuState ShadowSubMenu;
                        ShadowSubMenu.LabelIndentX = MenuRadioLabelIndentX;
                        ShadowSubMenu.MinWidth     = 240.0f;

                        if (EditorWidgets::BeginSubMenu(ShadowSubMenu, ShadowMenuPopupId, TEXT("Shadow Debug")))
                        {
                            for (const FDebugItem& Item : ShadowDebugItems)
                            {
                                if (DrawRadioMenuItem(Item.Label, DebugView == Item.View, true, true, nullptr))
                                {
                                    DebugView          = Item.View;
                                    bRequestClosePopup = true;
                                }
                            }

                            EditorWidgets::EndSubMenu(ShadowSubMenu);
                        }
                    }

                    {
                        FSubMenuState RayTracingSubMenu;
                        RayTracingSubMenu.LabelIndentX = MenuRadioLabelIndentX;
                        RayTracingSubMenu.MinWidth     = 240.0f;

                        if (EditorWidgets::BeginSubMenu(RayTracingSubMenu, RayTracingMenuPopupId, TEXT("Ray Tracing")))
                        {
                            for (const FDebugItem& Item : RayTracingDebugItems)
                            {
                                if (DrawRadioMenuItem(Item.Label, DebugView == Item.View, true, true, nullptr))
                                {
                                    DebugView          = Item.View;
                                    bRequestClosePopup = true;
                                }
                            }

                            EditorWidgets::EndSubMenu(RayTracingSubMenu);
                        }
                    }

                    {
                        FSubMenuState SecondarySubMenu;
                        SecondarySubMenu.LabelIndentX = MenuRadioLabelIndentX;
                        SecondarySubMenu.MinWidth     = 240.0f;

                        if (EditorWidgets::BeginSubMenu(SecondarySubMenu, SecondaryMenuPopupId, TEXT("Secondary View")))
                        {
                            if (DrawRadioMenuItem(TEXT("None"), SecondaryDebugView == FSceneRenderView::EDebugView::None, true, true, nullptr))
                            {
                                SecondaryDebugView = FSceneRenderView::EDebugView::None;
                                bRequestClosePopup = true;
                            }

                            EditorWidgets::MenuSeparator();

                            for (const FDebugItem& Item : BaseViewItems)
                            {
                                const bool bIsLitEntry = (Item.View == FSceneRenderView::EDebugView::None);
                                const FSceneRenderView::EDebugView TargetView = bIsLitEntry ? FSceneRenderView::EDebugView::Lit : Item.View;
                                if (DrawRadioMenuItem(Item.Label, SecondaryDebugView == TargetView, true, true, nullptr))
                                {
                                    SecondaryDebugView = TargetView;
                                    bRequestClosePopup = true;
                                }
                            }

                            for (const FDebugItem& Item : ShadowDebugItems)
                            {
                                if (DrawRadioMenuItem(Item.Label, SecondaryDebugView == Item.View, true, true, nullptr))
                                {
                                    SecondaryDebugView = Item.View;
                                    bRequestClosePopup = true;
                                }
                            }

                            for (const FDebugItem& Item : RayTracingDebugItems)
                            {
                                if (DrawRadioMenuItem(Item.Label, SecondaryDebugView == Item.View, true, true, nullptr))
                                {
                                    SecondaryDebugView = Item.View;
                                    bRequestClosePopup = true;
                                }
                            }

                            EditorWidgets::EndSubMenu(SecondarySubMenu);
                        }
                    }

                    {
                        EditorWidgets::MenuLabeledSeparator(TEXT("CHANNELS"));

                        // Isolating a component only means anything once a debug view is being drawn
                        const bool bChannelsEnabled = DebugView != FSceneRenderView::EDebugView::None;
                        if (!bChannelsEnabled)
                        {
                            ImGui::BeginDisabled();
                        }

                        const float ChannelIndentX     = 20.0f;
                        const float ChannelRowWidth    = ImGui::GetContentRegionAvail().x - (ChannelIndentX * 2.0f);
                        const float ChannelButtonWidth = Math::Max(Math::Floor(ChannelRowWidth * 0.25f), 1.0f);
                        const float ChannelHeight      = ImGui::GetFrameHeight();

                        const auto DrawChannelToggle = [&](const CHAR_T* Label, FSceneRenderView::EDebugViewChannel Channel, ImDrawFlags Corners)
                        {
                            const bool bSelected = IsEnumFlagSet(DebugViewChannelMask, Channel);
                            if (EditorWidgets::DrawButton(Label, ImVec2(ChannelButtonWidth, ChannelHeight), bSelected, Corners))
                            {
                                DebugViewChannelMask ^= Channel;
                            }
                        };

                        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ChannelIndentX);

                        DrawChannelToggle(TEXT("R##DebugViewChannelR"), FSceneRenderView::EDebugViewChannel::Red, ImDrawFlags_RoundCornersLeft);

                        ImGui::SameLine(0.0f, 0.0f);
                        DrawChannelToggle(TEXT("G##DebugViewChannelG"), FSceneRenderView::EDebugViewChannel::Green, ImDrawFlags_RoundCornersNone);

                        ImGui::SameLine(0.0f, 0.0f);
                        DrawChannelToggle(TEXT("B##DebugViewChannelB"), FSceneRenderView::EDebugViewChannel::Blue, ImDrawFlags_RoundCornersNone);

                        ImGui::SameLine(0.0f, 0.0f);
                        DrawChannelToggle(TEXT("A##DebugViewChannelA"), FSceneRenderView::EDebugViewChannel::Alpha, ImDrawFlags_RoundCornersRight);

                        if (!bChannelsEnabled)
                        {
                            ImGui::EndDisabled();
                        }
                    }

                    if (bRequestClosePopup)
                    {
                        ImGui::CloseCurrentPopup();
                    }

                    EditorWidgets::EndMenuPopup();
                }
            }

            ImGui::EndChild();

            const float ItemSpacingY = ImGui::GetStyle().ItemSpacing.y;
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ItemSpacingY);
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
        }

        // Update the relative viewport position
        const ImVec2 ContentPos = ImGui::GetCursorScreenPos();
        HostViewport->SetPosition(FIntVector2(static_cast<int32>(ContentPos.x), static_cast<int32>(ContentPos.y)), EViewportPositionSpace::Screen);

        // Update the viewport image that we will render to
        const ImVec2 ContentSize = ImGui::GetContentRegionAvail();
        CachedViewportSize = FIntVector2(static_cast<int32>(ContentSize.x), static_cast<int32>(ContentSize.y));
        HostViewport->SetSize(CachedViewportSize);

        // Draw the viewport texture
        ImGui::Image(&ViewportImage, ContentSize);
        const ImVec2 ImageMin  = ImGui::GetItemRectMin();
        const ImVec2 ImageSize = ImGui::GetItemRectSize();

        CachedImageMin      = ImageMin;
        CachedImageSize     = ImageSize;
        CachedImageDrawList = ImGui::GetWindowDrawList();

        // ---------------------------------------------------------------------
        // Viewport activation
        // ---------------------------------------------------------------------

        ImGui::SetCursorScreenPos(ImageMin);

        const ImGuiButtonFlags ButtonFlags =
            ImGuiButtonFlags_MouseButtonLeft |
            ImGuiButtonFlags_MouseButtonRight |
            ImGuiButtonFlags_MouseButtonMiddle;

        ImGui::InvisibleButton("##ViewportInputArea", ImageSize, ButtonFlags);

        const bool bWasViewportInputActive = bViewportInputActive;
        const bool bClickedLeft            = ImGui::IsItemClicked(ImGuiMouseButton_Left);
        const bool bClickedRight           = ImGui::IsItemClicked(ImGuiMouseButton_Right);
        const bool bClickedMiddle          = ImGui::IsItemClicked(ImGuiMouseButton_Middle);
        const bool bAnyItemClick           = bClickedLeft || bClickedRight || bClickedMiddle;
        const bool bViewportImageHovered   = ImGui::IsItemHovered();
        const bool bViewportImageActive    = ImGui::IsItemActive();

        if (bAnyItemClick)
        {
            bViewportInputActive = true;

            if (HostViewport && FApplication::IsInitialized())
            {
                FApplication::Get().SetFocusElement(HostViewport);
            }
        }

        // ---------------------------------------------------------------------
        // Run-mode
        // ---------------------------------------------------------------------

        const bool bPlayModeActive = EditorEngine && !EditorEngine->IsEditing();

        // Esc hands the mouse back so the panels can be reached again, clicking the viewport takes it back.
        // ImGui is asked about the key and the click here rather than the viewport handling them itself, because
        // while passthrough is off the editor's input never reaches FSceneViewport.
        if (bPlayModeActive)
        {
            if (const TSharedPtr<FSceneViewport> SceneViewport = EditorEngine->GetSceneViewport())
            {
                if (SceneViewport->IsMouseCaptured())
                {
                    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                    {
                        SceneViewport->ReleaseMouse();
                    }
                }
                else if (bAnyItemClick)
                {
                    SceneViewport->CaptureMouse();
                }
            }
        }

        // ---------------------------------------------------------------------
        // Editor picking (ObjectID readback request) 
        // --------------------------------------------------------------------- 
 
        const bool bBlockPickForGizmo = 
            EditorGuizmo::IsUsingAny() || 
            EditorGuizmo::IsOver() || 
            EditorGuizmo::IsUsingViewManipulate() ||
            EditorGuizmo::IsViewManipulateHovered();

        FIntVector2 RawMouseDelta;
        if (const TSharedPtr<FSceneViewport> SceneViewport = EditorEngine->GetSceneViewport())
        {
            RawMouseDelta = SceneViewport->ConsumeHighPrecisionMouseDelta();
        }

        const bool bContextMenuOpen = ImGui::IsPopupOpen(StringCast<ANSICHAR>(VIEWPORT_CONTEXT_MENU_ID).Get());
        if (bClickedRight)
        {
            bRightMousePressedOnImage = true;
            RightMouseDragDistance    = 0.0f;
        }

        if (bRightMousePressedOnImage && ImGui::IsMouseDown(ImGuiMouseButton_Right))
        {
            const ImVec2 MouseDelta = ImGui::GetIO().MouseDelta;
            RightMouseDragDistance += Math::Abs(MouseDelta.x) + Math::Abs(MouseDelta.y);
            RightMouseDragDistance += float(Math::Abs(RawMouseDelta.X) + Math::Abs(RawMouseDelta.Y));
        }

        const bool bCanControlEditorCamera =
            bViewportInputActive &&
            !bBlockPickForGizmo &&
            !bContextMenuOpen &&
            !bPlayModeActive &&
            (bViewportImageHovered || bViewportImageActive || bMouseLookActive);

        if (bCanControlEditorCamera)
        {
            const ImGuiIO& IO = ImGui::GetIO();

            PendingCameraInput.LookDelta        = FVector2(IO.MouseDelta.x, IO.MouseDelta.y);
            PendingCameraInput.PanDelta         = PendingCameraInput.LookDelta;
            PendingCameraInput.WheelDelta       = IO.MouseWheel;
            PendingCameraInput.bLeftMouseDown   = ImGui::IsMouseDown(ImGuiMouseButton_Left);
            PendingCameraInput.bRightMouseDown  = ImGui::IsMouseDown(ImGuiMouseButton_Right);
            PendingCameraInput.bMiddleMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Middle);
            PendingCameraInput.bAltDown         = IO.KeyAlt;
        #if PLATFORM_MACOS
            PendingCameraInput.bCmdDown         = FApplication::Get().GetModifierKeyState().IsSuperDown();
        #endif
            PendingCameraInput.bBoost           = IO.KeyShift || ImGui::IsKeyDown(ImGuiKey_GamepadL3);
            PendingCameraInput.bFocusPressed    = ImGui::IsKeyPressed(ImGuiKey_F, false);

            const float GamepadMoveRight = AnalogInput::ApplyDeadzone(
                ImGui::GetKeyData(ImGuiKey_GamepadLStickLeft)->AnalogValue -
                ImGui::GetKeyData(ImGuiKey_GamepadLStickRight)->AnalogValue,
                AnalogInput::GetDeadzone(EAnalogSourceName::LeftThumbX));

            const float GamepadMoveForward = AnalogInput::ApplyDeadzone(
                ImGui::GetKeyData(ImGuiKey_GamepadLStickUp)->AnalogValue -
                ImGui::GetKeyData(ImGuiKey_GamepadLStickDown)->AnalogValue,
                AnalogInput::GetDeadzone(EAnalogSourceName::LeftThumbY));

            const bool bKeyboardFlyActive =
                PendingCameraInput.bRightMouseDown &&
                !PendingCameraInput.bAltDown;

            PendingCameraInput.bResetPressed =
                bKeyboardFlyActive && ImGui::IsKeyPressed(ImGuiKey_R, false);

            const float MoveRight =
                (bKeyboardFlyActive && ImGui::IsKeyDown(ImGuiKey_A) ? 1.0f : 0.0f) -
                (bKeyboardFlyActive && ImGui::IsKeyDown(ImGuiKey_D) ? 1.0f : 0.0f) +
                GamepadMoveRight;

            const float MoveUp =
                (bKeyboardFlyActive && ImGui::IsKeyDown(ImGuiKey_Q) ? 1.0f : 0.0f) -
                (bKeyboardFlyActive && ImGui::IsKeyDown(ImGuiKey_E) ? 1.0f : 0.0f);

            const float MoveForward =
                (bKeyboardFlyActive && ImGui::IsKeyDown(ImGuiKey_W) ? 1.0f : 0.0f) -
                (bKeyboardFlyActive && ImGui::IsKeyDown(ImGuiKey_S) ? 1.0f : 0.0f) +
                GamepadMoveForward;

            PendingCameraInput.MoveAxis = FVector3(
                Math::Clamp(MoveRight, -1.0f, 1.0f),
                Math::Clamp(MoveUp, -1.0f, 1.0f),
                Math::Clamp(MoveForward, -1.0f, 1.0f));

            PendingCameraInput.bFlyActive =
                bKeyboardFlyActive ||
                Math::Abs(GamepadMoveRight) > 0.01f ||
                Math::Abs(GamepadMoveForward) > 0.01f;

            const float RotateRight =
                (ImGui::IsKeyDown(ImGuiKey_RightArrow) ? 1.0f : 0.0f) -
                (ImGui::IsKeyDown(ImGuiKey_LeftArrow) ? 1.0f : 0.0f) +
                AnalogInput::ApplyDeadzone(
                    ImGui::GetKeyData(ImGuiKey_GamepadRStickRight)->AnalogValue -
                    ImGui::GetKeyData(ImGuiKey_GamepadRStickLeft)->AnalogValue,
                    AnalogInput::GetDeadzone(EAnalogSourceName::RightThumbX));

            const float RotateDown =
                (ImGui::IsKeyDown(ImGuiKey_DownArrow) ? 1.0f : 0.0f) -
                (ImGui::IsKeyDown(ImGuiKey_UpArrow) ? 1.0f : 0.0f) +
                AnalogInput::ApplyDeadzone(
                    ImGui::GetKeyData(ImGuiKey_GamepadRStickDown)->AnalogValue -
                    ImGui::GetKeyData(ImGuiKey_GamepadRStickUp)->AnalogValue,
                    AnalogInput::GetDeadzone(EAnalogSourceName::RightThumbY));

            PendingCameraInput.RotationAxis = FVector2(
                Math::Clamp(RotateRight, -1.0f, 1.0f),
                Math::Clamp(RotateDown, -1.0f, 1.0f));

            const bool bWantsMouseLook =
                PendingCameraInput.bRightMouseDown &&
                !PendingCameraInput.bAltDown;

            if (bWantsMouseLook && !bMouseLookActive && bViewportImageHovered)
            {
                bMouseLookActive         = true;
                bCursorWasVisible        = FApplication::Get().IsCursorVisible();
                MouseLookRestorePosition = FApplication::Get().GetCursorPosition();
                bRawLookActive           = FApplication::Get().SetHighPrecisionMouseMode(FApplication::Get().GetFocusWindow(), EHighPrecisionMouseMode::Enabled);

                if (bRawLookActive)
                {
                    FApplication::Get().ShowCursor(false);
                }
            }

            if (bMouseLookActive)
            {
                if (bWantsMouseLook)
                {
                    if (bRawLookActive)
                    {
                        PendingCameraInput.LookDelta = FVector2(float(RawMouseDelta.X), float(RawMouseDelta.Y));
                    }
                }
                else
                {
                    EndMouseLook();
                }
            }
        }
        else
        {
            if (bViewportImageHovered && !bBlockPickForGizmo && !bContextMenuOpen)
            {
                const ImGuiIO& IO = ImGui::GetIO();
                PendingCameraInput.WheelDelta = IO.MouseWheel;
                PendingCameraInput.bAltDown   = IO.KeyAlt;
            }

            EndMouseLook();
        }

        const bool bBlockPickForCamera =
            bMouseLookActive ||
             bContextMenuOpen ||
             bPlayModeActive ||
             PendingCameraInput.bAltDown ||
             PendingCameraInput.bCmdDown ||
             PendingCameraInput.bMiddleMouseDown;
 
        // Maps a point on the drawn image to a texel of the ObjectID target, shared by the click pick and the box select
        const auto ViewportPointToPixel = [&](const ImVec2& ScreenPos, uint32& OutPixelX, uint32& OutPixelY)
        {
            FRHITexture* ViewportTexture = ViewportImage.GetTexture();

            const uint32 RenderWidth  = ViewportTexture ? ViewportTexture->GetDesc().Extent.X : static_cast<uint32>(ContentSize.x);
            const uint32 RenderHeight = ViewportTexture ? ViewportTexture->GetDesc().Extent.Y : static_cast<uint32>(ContentSize.y);

            const float SafeW = ImageSize.x > 0.0f ? ImageSize.x : 1.0f;
            const float SafeH = ImageSize.y > 0.0f ? ImageSize.y : 1.0f;

            const float U = Math::Clamp((ScreenPos.x - ImageMin.x) / SafeW, 0.0f, 1.0f);
            const float V = Math::Clamp((ScreenPos.y - ImageMin.y) / SafeH, 0.0f, 1.0f);

            OutPixelX = RenderWidth  > 0 ? Math::Min(static_cast<uint32>(U * float(RenderWidth)),  RenderWidth  - 1) : 0;
            OutPixelY = RenderHeight > 0 ? Math::Min(static_cast<uint32>(V * float(RenderHeight)), RenderHeight - 1) : 0;
        };

        const bool bPickAllowed = !bBlockPickForGizmo && !bBlockPickForCamera && DebugView == FSceneRenderView::EDebugView::None;

        if (bClickedLeft)
        {
            // The press only arms the pick, which fires on release, so that a drag becomes a box select and not both
            bPickArmed = bWasViewportInputActive && bPickAllowed;
        }

        if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        {
            const ImVec2 ClickPos = ImGui::GetIO().MouseClickedPos[ImGuiMouseButton_Left];

            const float LocalXf = ClickPos.x - ImageMin.x;
            const float LocalYf = ClickPos.y - ImageMin.y;

            const bool bWasDrag  = ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left);
            const bool bOnImage  = LocalXf >= 0.0f && LocalYf >= 0.0f && LocalXf < ImageSize.x && LocalYf < ImageSize.y;

            if (bPickArmed && bPickAllowed && !bWasDrag && bOnImage && EditorEngine)
            {
                uint32 PixelX = 0;
                uint32 PixelY = 0;
                ViewportPointToPixel(ClickPos, PixelX, PixelY);

                // The result lands a frame or more later, so the modifier held right now has to be recorded
                EditorEngine->SetPendingPickAdditive(ImGui::GetIO().KeyCtrl);

                EditorEngine->RequestPick(PixelX, PixelY, EEditorPickPurpose::Selection);
            }

            bPickArmed = false;
        }

        // ---------------------------------------------------------------------
        // Box select, a plain left-drag over the image is otherwise unused
        // ---------------------------------------------------------------------

        if (!bPickAllowed)
        {
            bMarqueeActive = false;
        }
        else if (!bMarqueeActive && bViewportImageActive && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            const ImVec2 DragStart = ImGui::GetIO().MouseClickedPos[ImGuiMouseButton_Left];

            const bool bStartedOnImage =
                DragStart.x >= ImageMin.x && DragStart.x < (ImageMin.x + ImageSize.x) &&
                DragStart.y >= ImageMin.y && DragStart.y < (ImageMin.y + ImageSize.y);

            if (bStartedOnImage)
            {
                bMarqueeActive   = true;
                bMarqueeAdditive = ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeyShift;
                MarqueeStartPos  = FVector2(DragStart.x, DragStart.y);
            }
        }

        if (bMarqueeActive)
        {
            const ImVec2 MarqueeEnd = ImGui::GetMousePos();

            const ImVec2 BoxMin = ImVec2(Math::Min(MarqueeStartPos.X, MarqueeEnd.x), Math::Min(MarqueeStartPos.Y, MarqueeEnd.y));
            const ImVec2 BoxMax = ImVec2(Math::Max(MarqueeStartPos.X, MarqueeEnd.x), Math::Max(MarqueeStartPos.Y, MarqueeEnd.y));

            ImDrawList* DrawList = ImGui::GetWindowDrawList();
            DrawList->AddRectFilled(BoxMin, BoxMax, IM_COL32(0, 112, 224, 48));
            DrawList->AddRect(BoxMin, BoxMax, IM_COL32(0, 112, 224, 255));

            if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
            {
                bMarqueeActive = false;

                if (FEngine::IsInitialized())
                {
                    if (FWorld* World = FEngine::Get()->GetWorld())
                    {
                        if (IRendererModule* RendererModule = IRendererModule::Get())
                        {
                            uint32 MinPixelX = 0;
                            uint32 MinPixelY = 0;
                            uint32 MaxPixelX = 0;
                            uint32 MaxPixelY = 0;

                            ViewportPointToPixel(BoxMin, MinPixelX, MinPixelY);
                            ViewportPointToPixel(BoxMax, MaxPixelX, MaxPixelY);

                            if (EditorEngine)
                            {
                                EditorEngine->SetPendingRectPickAdditive(bMarqueeAdditive);
                            }

                            RendererModule->RequestEditorObjectPickRect(World->GetSceneInterface(), MinPixelX, MinPixelY, MaxPixelX, MaxPixelY);
                        }
                    }
                }
            }
        }

        // ---------------------------------------------------------------------
        // Delete the selection, so a box-select can be followed straight by Delete
        // ---------------------------------------------------------------------

        if (EditorEngine && !EditorGuizmo::IsUsingAny() && !ImGui::GetIO().WantTextInput &&
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Delete))
        {
            EditorEngine->RequestDeleteActors(EditorEngine->GetSelectedActors());
        }

        // ---------------------------------------------------------------------
        // Context menu
        // ---------------------------------------------------------------------

        constexpr float ContextMenuDragThreshold = 4.0f;

        const bool bWantsContextMenu =
            bRightMousePressedOnImage &&
            bViewportImageHovered &&
            ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
            RightMouseDragDistance <= ContextMenuDragThreshold &&
            !bBlockPickForGizmo &&
            !PendingCameraInput.bAltDown &&
            !PendingCameraInput.bCmdDown &&
            !PendingCameraInput.bMiddleMouseDown;

        if (ImGui::IsMouseReleased(ImGuiMouseButton_Right))
        {
            bRightMousePressedOnImage = false;
        }

        if (bWantsContextMenu)
        {
            const ImVec2 MousePos = ImGui::GetMousePos();
            const float  SafeW    = ImageSize.x > 0.0f ? ImageSize.x : 1.0f;
            const float  SafeH    = ImageSize.y > 0.0f ? ImageSize.y : 1.0f;

            ContextMenuNdc = FVector2(
                ((MousePos.x - ImageMin.x) / SafeW) * 2.0f - 1.0f,
                1.0f - ((MousePos.y - ImageMin.y) / SafeH) * 2.0f);

            if (FCameraComponent* Camera = GetViewCamera())
            {
                ContextMenuViewProjectionInverse = Camera->GetViewProjectionInverseMatrix();
            }

            ContextMenuActor         = nullptr;
            ContextMenuPickRequestId = 0;
            ComputeFallbackPlacement(ContextMenuNdc, ContextMenuLocation);

            uint32 PixelX = 0;
            uint32 PixelY = 0;

            if (ComputeViewportPixel(ImageMin, ImageSize, PixelX, PixelY))
            {
                ContextMenuPickRequestId = EditorEngine->RequestPick(PixelX, PixelY, EEditorPickPurpose::ContextMenu);
            }

            ImGui::OpenPopup(StringCast<ANSICHAR>(VIEWPORT_CONTEXT_MENU_ID).Get());
        }

        DrawContextMenu();

        // ---------------------------------------------------------------------
        // Active border
        // ---------------------------------------------------------------------
        
        if (bViewportInputActive || bPlayModeActive)
        {
            ImDrawList* DrawList = ImGui::GetWindowDrawList();

            // A running world gets its own colour, so it is obvious at a glance that the view belongs to the game
            ImU32 BorderColorU32 = IM_COL32(9, 92, 176, 255);
            if (bPlayModeActive)
            {
                BorderColorU32 = EditorEngine->IsPaused() ? IM_COL32(214, 154, 32, 255) : IM_COL32(46, 168, 76, 255);
            }

            const float BorderThickness = bPlayModeActive ? 3.0f : 2.0f;

            const ImVec2 BorderMin = ImVec2(ContentPos.x + 0.5f, ContentPos.y + 0.5f);
            const ImVec2 BorderMax = ImVec2(ContentPos.x + ContentSize.x - 0.5f, ContentPos.y + ContentSize.y - 0.5f);

            DrawList->AddRect(BorderMin, BorderMax, BorderColorU32, 0.0f, ImDrawFlags_None, BorderThickness);
        }

        // ---------------------------------------------------------------------
        // Corner overlays
        // ---------------------------------------------------------------------

        const float OverlayMargin  = 6.0f;
        const float OverlayPadding = 4.0f;
        const float OverlayRight   = ContentPos.x + ContentSize.x - OverlayMargin;

        float OverlayTop = ContentPos.y + OverlayMargin;

        if (CVarDrawFps.GetValue())
        {
            char FpsText[16];
            FPlatformString::Snprintf(FpsText, ARRAY_COUNT(FpsText), "%d", FFrameProfiler::Get().GetFramesPerSecond());

            ImDrawList* DrawList = ImGui::GetWindowDrawList();
            
            const ImFont* Font     = ImGui::GetFont();
            const ImVec2  TextSize = Font->CalcTextSizeA(Font->FontSize, FLT_MAX, 0.0f, FpsText);

            const ImVec2 BoxMin  = ImVec2(OverlayRight - TextSize.x - OverlayPadding * 2.0f, OverlayTop);
            const ImVec2 BoxMax  = ImVec2(OverlayRight, OverlayTop + TextSize.y + OverlayPadding * 2.0f);
            const ImVec2 TextPos = ImVec2(BoxMin.x + OverlayPadding, BoxMin.y + OverlayPadding);

            DrawList->AddRectFilled(BoxMin, BoxMax, IM_COL32(32, 32, 32, 192), 0.0f);
            DrawList->AddText(TextPos, IM_COL32(0, 255, 50, 255), FpsText);

            OverlayTop = BoxMax.y + OverlayMargin;
        }

        if (SpeedOverlayTimer > 0.0f && CameraController)
        {
            const float Alpha        = Math::Clamp(SpeedOverlayTimer / SPEED_OVERLAY_FADE_TIME, 0.0f, 1.0f);
            const float MinSpeed     = FEditorCameraController::MinMoveSpeed;
            const float MaxSpeed     = FEditorCameraController::MaxMoveSpeed;
            const float Speed        = Math::Clamp(CameraController->GetMoveSpeed(), MinSpeed, MaxSpeed);
            const float Fraction     = Math::Log2(Speed / MinSpeed) / Math::Log2(MaxSpeed / MinSpeed);
            const float TrackWidth   = 120.0f;
            const float TrackHeight  = 4.0f;
            const float HandleRadius = 5.0f;

            const ImVec2 BoxMin = ImVec2(OverlayRight - (TrackWidth + (OverlayPadding + HandleRadius) * 2.0f), OverlayTop);
            const ImVec2 BoxMax = ImVec2(OverlayRight, OverlayTop + (HandleRadius + OverlayPadding) * 2.0f);

            const float TrackLeft = BoxMin.x + OverlayPadding + HandleRadius;
            const float TrackY    = (BoxMin.y + BoxMax.y) * 0.5f;
            const float HandleX   = TrackLeft + TrackWidth * Fraction;

            const ImU32 BackgroundColor = IM_COL32(32, 32, 32, static_cast<int32>(192.0f * Alpha));
            const ImU32 TrackColor      = IM_COL32(51, 51, 51, static_cast<int32>(255.0f * Alpha));
            const ImU32 FillColor       = IM_COL32(9, 92, 176, static_cast<int32>(255.0f * Alpha));
            const ImU32 HandleColor     = IM_COL32(220, 220, 220, static_cast<int32>(255.0f * Alpha));

            ImDrawList* DrawList = ImGui::GetWindowDrawList();
            DrawList->AddRectFilled(BoxMin, BoxMax, BackgroundColor, 3.0f);
            DrawList->AddRectFilled(
                ImVec2(TrackLeft, TrackY - TrackHeight * 0.5f),
                ImVec2(TrackLeft + TrackWidth, TrackY + TrackHeight * 0.5f),
                TrackColor,
                TrackHeight * 0.5f);
            DrawList->AddRectFilled(
                ImVec2(TrackLeft, TrackY - TrackHeight * 0.5f),
                ImVec2(HandleX, TrackY + TrackHeight * 0.5f),
                FillColor,
                TrackHeight * 0.5f);
            DrawList->AddCircleFilled(ImVec2(HandleX, TrackY), HandleRadius, HandleColor);
        }
    }

    EditorWidgets::EndEditorWindow();

    ImGui::PopStyleVar(); // WindowPadding
}

void FEditorViewportWidget::UpdateCamera(float DeltaTime)
{
    if (CameraController)
    {
        CameraController->UpdateProjection(CachedViewportSize);

        // While playing the viewport belongs to the game, so the editor camera stops taking input. Feeding it an
        // empty state rather than skipping the tick lets it damp to a stop instead of freezing mid-glide.
        const FEditorCameraInputState CameraInput = (EditorEngine && !EditorEngine->IsEditing())
            ? FEditorCameraInputState()
            : PendingCameraInput;

        CameraController->Tick(DeltaTime, CameraInput, EditorEngine ? EditorEngine->GetSelectedActor() : nullptr);

        if (CameraController->ConsumeMoveSpeedChanged())
        {
            SpeedOverlayTimer = SPEED_OVERLAY_HOLD_TIME + SPEED_OVERLAY_FADE_TIME;
        }
        else
        {
            SpeedOverlayTimer = Math::Max(SpeedOverlayTimer - DeltaTime, 0.0f);
        }
    }
}

FCameraComponent* FEditorViewportWidget::GetViewCamera() const
{
    return CameraController ? CameraController->GetCamera() : nullptr;
}

void FEditorViewportWidget::OnActorRemoved(FActor* Actor)
{
    if (CameraController)
    {
        CameraController->OnActorRemoved(Actor);
    }

    if (ContextMenuActor == Actor)
    {
        ContextMenuActor = nullptr;
    }
}

bool FEditorViewportWidget::ComputeFallbackPlacement(const FVector2& Ndc, FVector3& OutLocation) const
{
    FCameraComponent* Camera = GetViewCamera();
    if (!Camera)
    {
        return false;
    }

    const FMatrix4& ViewProjectionInverse = Camera->GetViewProjectionInverseMatrix();

    const FVector4 NearWorld = ViewProjectionInverse.Transform(FVector4(Ndc.X, Ndc.Y, 0.0f, 1.0f));
    const FVector4 FarWorld  = ViewProjectionInverse.Transform(FVector4(Ndc.X, Ndc.Y, 1.0f, 1.0f));

    if (Math::Abs(NearWorld.W) < 1e-6f || Math::Abs(FarWorld.W) < 1e-6f)
    {
        return false;
    }

    const FVector3 RayStart     = FVector3(NearWorld.X, NearWorld.Y, NearWorld.Z) / NearWorld.W;
    const FVector3 RayEnd       = FVector3(FarWorld.X, FarWorld.Y, FarWorld.Z) / FarWorld.W;
    const FVector3 RayDirection = (RayEnd - RayStart).GetNormalized();

    constexpr float MaxGroundDistance = 1000.0f;

    if (Math::Abs(RayDirection.Y) > 1e-4f)
    {
        const float Distance = -RayStart.Y / RayDirection.Y;
        if (Distance > 0.0f && Distance < MaxGroundDistance)
        {
            OutLocation = RayStart + (RayDirection * Distance);
            return true;
        }
    }

    constexpr float DefaultDistance = 10.0f;

    OutLocation = Camera->GetPosition() + (Camera->GetForwardVector() * DefaultDistance);
    return true;
}

void FEditorViewportWidget::DrawContextMenu()
{
    if (!EditorWidgets::BeginPopupContext(VIEWPORT_CONTEXT_MENU_ID))
    {
        return;
    }

    FWorld* World = FEngine::IsInitialized() ? FEngine::Get()->GetWorld() : nullptr;

    EditorWidgets::MenuLabeledSeparator(TEXT("Place Actor"));

    bool bRequestClosePopup = false;

    if (FActor* NewActor = EditorActorFactory::DrawPlaceActorMenu(World, ContextMenuLocation))
    {
        EditorEngine->SetSelectedActor(NewActor);
        bRequestClosePopup = true;
    }

    if (ContextMenuActor)
    {
        EditorWidgets::MenuLabeledSeparator(TEXT("Actor"));

        if (EditorWidgets::MenuItem(TEXT("Focus"), TEXT("F")))
        {
            if (CameraController)
            {
                CameraController->FocusOn(ContextMenuActor);
            }
        }

        if (EditorWidgets::MenuItem(TEXT("Delete"), TEXT("Delete")))
        {
            EditorEngine->RequestDeleteActor(ContextMenuActor);
            ContextMenuActor = nullptr;
        }
    }

    if (bRequestClosePopup)
    {
        ImGui::CloseCurrentPopup();
    }

    EditorWidgets::EndPopupContext();
}

void FEditorViewportWidget::OnContextMenuPickResult(const FEditorPickResult& Result, FActor* PickedActor)
{
    if (Result.RequestId != ContextMenuPickRequestId)
    {
        return;
    }

    ContextMenuActor = PickedActor;

    if (Result.bHasDepth)
    {
        const FVector4 Clip  = FVector4(ContextMenuNdc.X, ContextMenuNdc.Y, Result.DeviceDepth, 1.0f);
        const FVector4 World = ContextMenuViewProjectionInverse.Transform(Clip);

        if (Math::Abs(World.W) > 1e-6f)
        {
            ContextMenuLocation = FVector3(World.X, World.Y, World.Z) / World.W;
        }
    }
}

bool FEditorViewportWidget::ConsumeCameraCut()
{
    return CameraController && CameraController->ConsumeCameraCut();
}

void FEditorViewportWidget::EndMouseLook()
{
    if (!bMouseLookActive || !FApplication::IsInitialized())
    {
        bMouseLookActive = false;
        bRawLookActive   = false;
        return;
    }

    if (bRawLookActive)
    {
        FApplication::Get().SetHighPrecisionMouseMode(FApplication::Get().GetFocusWindow(), EHighPrecisionMouseMode::Disabled);
        FApplication::Get().SetCursorPosition(MouseLookRestorePosition);
        FApplication::Get().ShowCursor(bCursorWasVisible);
    }

    bMouseLookActive = false;
    bRawLookActive   = false;
}

void FEditorViewportWidget::ResetInputState()
{
    EndMouseLook();

    bViewportInputActive      = false;
    bRightMousePressedOnImage = false;
    RightMouseDragDistance    = 0.0f;
    PendingCameraInput        = FEditorCameraInputState();
}

void FEditorViewportWidget::FocusOnActor(FActor* Actor)
{
    if (Actor && CameraController)
    {
        CameraController->FocusOn(Actor);
    }
}

bool FEditorViewportWidget::ComputeViewportPixel(const ImVec2& ImageMin, const ImVec2& ImageSize, uint32& OutPixelX, uint32& OutPixelY) const
{
    const ImVec2 MousePos = ImGui::GetMousePos();

    const float LocalXf = MousePos.x - ImageMin.x;
    const float LocalYf = MousePos.y - ImageMin.y;

    if (LocalXf < 0.0f || LocalYf < 0.0f || LocalXf >= ImageSize.x || LocalYf >= ImageSize.y)
    {
        return false;
    }

    FRHITexture* ViewportTexture = ViewportImage.GetTexture();

    const uint32 RenderWidth  = ViewportTexture ? ViewportTexture->GetDesc().Extent.X : static_cast<uint32>(ImageSize.x);
    const uint32 RenderHeight = ViewportTexture ? ViewportTexture->GetDesc().Extent.Y : static_cast<uint32>(ImageSize.y);

    const float SafeW = ImageSize.x > 0.0f ? ImageSize.x : 1.0f;
    const float SafeH = ImageSize.y > 0.0f ? ImageSize.y : 1.0f;

    const float U = LocalXf / SafeW;
    const float V = LocalYf / SafeH;

    OutPixelX = RenderWidth  > 0 ? Math::Min(static_cast<uint32>(U * float(RenderWidth)),  RenderWidth  - 1) : 0;
    OutPixelY = RenderHeight > 0 ? Math::Min(static_cast<uint32>(V * float(RenderHeight)), RenderHeight - 1) : 0;
    return true;
}

void FEditorViewportWidget::SetViewport(const TSharedPtr<FViewport>& InViewport)
{
    HostViewport = InViewport;
}

void FEditorViewportWidget::SetViewportImage(FRHITextureRef InViewportImage)
{
    if (InViewportImage)
    {
        ViewportImage = FImGuiTexture(InViewportImage);
        ViewportImage.bEnableLinearSampler = false;
        ViewportImage.bEnableBlending      = false;
    }
}

FIntVector2 FEditorViewportWidget::GetViewportSize() const
{
    if (CachedViewportSize.X > 0 && CachedViewportSize.Y > 0)
    {
        return CachedViewportSize;
    }

    if (ImGuiWindow* ViewportWindow = ImGui::FindWindowByName("Viewport"))
    {
        const ImVec2 Size = ViewportWindow->ContentRegionRect.GetSize();
        return FIntVector2(static_cast<int32>(Size.x), static_cast<int32>(Size.y));
    }

    return FIntVector2(1920, 1080);
}

FSceneRenderView::EDebugView FEditorViewportWidget::GetDebugView() const
{
    return DebugView;
}

FSceneRenderView::EDebugView FEditorViewportWidget::GetSecondaryDebugView() const
{
    return SecondaryDebugView;
}

FSceneRenderView::EDebugViewChannel FEditorViewportWidget::GetDebugViewChannelMask() const
{
    return DebugViewChannelMask;
}
