package info.cemu.cemu.settings.graphics

import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import info.cemu.cemu.common.ui.components.Button
import info.cemu.cemu.common.ui.components.ScreenContent
import info.cemu.cemu.common.ui.components.SingleSelection
import info.cemu.cemu.common.ui.components.Toggle
import info.cemu.cemu.common.ui.localization.tr
import info.cemu.cemu.nativeinterface.NativeEmulation
import info.cemu.cemu.nativeinterface.NativeSettings

private val ScalingFilterChoices = listOf(
    NativeSettings.ScalingFilter.BILINEAR_FILTER,
    NativeSettings.ScalingFilter.BICUBIC_FILTER,
    NativeSettings.ScalingFilter.BICUBIC_HERMITE_FILTER,
    NativeSettings.ScalingFilter.NEAREST_NEIGHBOR_FILTER
)

@Composable
fun GraphicsSettingsScreen(navigateBack: () -> Unit, goToCustomDriversSettings: () -> Unit) {
    val supportsLoadingCustomDrivers = remember { NativeEmulation.supportsLoadingCustomDriver() }

    ScreenContent(
        appBarText = tr("Graphics settings"),
        navigateBack = navigateBack,
    ) {
        if (supportsLoadingCustomDrivers) {
            Button(
                label = tr("Custom drivers"),
                onClick = goToCustomDriversSettings
            )
        }
        Toggle(
            label = tr("Async shader compile"),
            description = tr("Enables async shader and pipeline compilation. Reduces stutter at the cost of objects not rendering for a short time.\nVulkan only"),
            initialCheckedState = NativeSettings::getAsyncShaderCompile,
            onCheckedChanged = NativeSettings::setAsyncShaderCompile,
        )
        SingleSelection(
            label = tr("VSync"),
            initialChoice = NativeSettings::getVsyncMode,
            onChoiceChanged = NativeSettings::setVsyncMode,
            choiceToString = { vsyncModeToString(it) },
            choices = listOf(
                NativeSettings.VSyncMode.OFF,
                NativeSettings.VSyncMode.DOUBLE_BUFFERING,
                NativeSettings.VSyncMode.TRIPLE_BUFFERING
            ),
        )
        Toggle(
            label = tr("Detailed performance log (a bit slower)"),
            description = tr("Adds extra measurements to the log file. Only turn on when asked to share a log for troubleshooting. Takes effect for the next started game"),
            initialCheckedState = NativeSettings::getDetailedLog,
            onCheckedChanged = NativeSettings::setDetailedLog,
        )
        Toggle(
            label = tr("Let GPU work a frame ahead (experimental)"),
            description = tr("Lets the game get one extra frame ahead of the GPU. Can give smoother, higher frame rates but adds about one frame (~16 ms) of input delay. Takes effect for the next started game"),
            initialCheckedState = NativeSettings::getDeeperFrameQueue,
            onCheckedChanged = NativeSettings::setDeeperFrameQueue,
        )
        Toggle(
            label = tr("Don't wait for GPU at end of frame (experimental)"),
            description = tr("Normally the game stops after each frame until the GPU is completely done. This lets the game already start on the next frame. Can speed up some games. Turn off if graphics flicker or the game misbehaves. Takes effect for the next started game"),
            initialCheckedState = NativeSettings::getSkipDrawDoneSync,
            onCheckedChanged = NativeSettings::setSkipDrawDoneSync,
        )
        Toggle(
            label = tr("Lighter GPU waits (experimental)"),
            description = tr("Lets the GPU start preparing the next drawing step while it is still finishing the previous one. Can speed up some games. Turn off if graphics flicker or look wrong. Takes effect for the next started game"),
            initialCheckedState = NativeSettings::getNarrowBarriers,
            onCheckedChanged = NativeSettings::setNarrowBarriers,
        )
        Toggle(
            label = tr("Fewer render breaks (experimental)"),
            description = tr("Sends game data to the GPU before drawing instead of in the middle of it, so the GPU has to stop and restart less often. Can speed up some games. Turn off if graphics flicker or look wrong. Takes effect for the next started game"),
            initialCheckedState = NativeSettings::getHoistUploads,
            onCheckedChanged = NativeSettings::setHoistUploads,
        )
        Toggle(
            label = tr("Compact textures (ASTC, saves memory)"),
            description = tr("Stores common game textures in a compact format that your GPU can read directly. Uses much less memory. Turn off if textures look wrong. Takes effect for the next started game"),
            initialCheckedState = NativeSettings::getAstcTextures,
            onCheckedChanged = NativeSettings::setAstcTextures,
        )
        Toggle(
            label = tr("Reuse identical small render passes (experimental)"),
            description = tr("Skips small internal drawing steps whose input is exactly the same as the last time. Can speed up some games a lot. Turn off if graphics look wrong. Takes effect for the next started game"),
            initialCheckedState = NativeSettings::getReuseSmallPasses,
            onCheckedChanged = NativeSettings::setReuseSmallPasses,
        )
        Toggle(
            label = tr("Skip stream-out draws (test)"),
            description = tr("Skips draws that use stream-out. Can be faster on Mali GPUs, but some effects may be missing. Takes effect for the next started game"),
            initialCheckedState = NativeSettings::getSkipStreamout,
            onCheckedChanged = NativeSettings::setSkipStreamout,
        )
        Toggle(
            label = tr("Accurate barriers"),
            description = tr("Disabling the accurate barriers option will lead to flickering graphics but may improve performance. It is highly recommended to leave it turned on"),
            initialCheckedState = NativeSettings::getAccurateBarriers,
            onCheckedChanged = NativeSettings::setAccurateBarriers,
        )
        SingleSelection(
            label = tr("Fullscreen scaling"),
            initialChoice = NativeSettings::getFullscreenScaling,
            onChoiceChanged = NativeSettings::setFullscreenScaling,
            choiceToString = { fullscreenScalingModeToString(it) },
            choices = listOf(
                NativeSettings.FullscreenScaling.KEEP_ASPECT_RATIO,
                NativeSettings.FullscreenScaling.STRETCH
            ),
        )
        SingleSelection(
            label = tr("Upscale filter"),
            initialChoice = NativeSettings::getUpscalingFilter,
            onChoiceChanged = NativeSettings::setUpscalingFilter,
            choiceToString = { scalingFilterToString(it) },
            choices = ScalingFilterChoices,
        )
        SingleSelection(
            label = tr("Downscale filter"),
            initialChoice = NativeSettings::getDownscalingFilter,
            onChoiceChanged = NativeSettings::setDownscalingFilter,
            choiceToString = { scalingFilterToString(it) },
            choices = ScalingFilterChoices,
        )
    }
}

private fun scalingFilterToString(scalingFilter: Int) = when (scalingFilter) {
    NativeSettings.ScalingFilter.BILINEAR_FILTER -> tr("Bilinear")
    NativeSettings.ScalingFilter.BICUBIC_FILTER -> tr("Bicubic")
    NativeSettings.ScalingFilter.BICUBIC_HERMITE_FILTER -> tr("Hermite")
    NativeSettings.ScalingFilter.NEAREST_NEIGHBOR_FILTER -> tr("Nearest neighbor")
    else -> throw IllegalArgumentException("Invalid scaling filter:  $scalingFilter")
}

private fun vsyncModeToString(vsyncMode: Int) = when (vsyncMode) {
    NativeSettings.VSyncMode.OFF -> tr("Off")
    NativeSettings.VSyncMode.DOUBLE_BUFFERING -> tr("Double buffering")
    NativeSettings.VSyncMode.TRIPLE_BUFFERING -> tr("Triple buffering")
    else -> throw IllegalArgumentException("Invalid vsync mode: $vsyncMode")
}

private fun fullscreenScalingModeToString(fullscreenScaling: Int) = when (fullscreenScaling) {
    NativeSettings.FullscreenScaling.KEEP_ASPECT_RATIO -> tr("Keep aspect ratio")
    NativeSettings.FullscreenScaling.STRETCH -> tr("Stretch")
    else -> throw IllegalArgumentException("Invalid fullscreen scaling mode:  $fullscreenScaling")
}