// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.gui;

import com.example.vulkan.NativeVulkan;
import com.example.client.ClientWeather;
import com.example.client.config.SkyPreset;

import net.minecraft.client.gui.GuiGraphicsExtractor;
import net.minecraft.client.input.KeyEvent;
import net.minecraft.client.input.MouseButtonEvent;
import net.minecraft.client.gui.components.CycleButton;
import net.minecraft.client.gui.components.AbstractSliderButton;
import net.minecraft.client.gui.components.AbstractWidget;
import net.minecraft.client.gui.components.OptionsList;
import net.minecraft.client.gui.components.events.GuiEventListener;
import net.minecraft.client.gui.narration.NarratableEntry;
import net.minecraft.client.Options;
import net.minecraft.client.gui.screens.Screen;
import net.minecraft.client.gui.screens.options.OptionsSubScreen;
import net.minecraft.client.gui.components.Button;

import net.minecraft.network.chat.Component;
import com.example.client.config.RTXSettingsConfig;
import java.util.ArrayList;
import java.util.List;
import java.util.function.IntConsumer;
import java.util.function.DoubleConsumer;
import java.lang.reflect.Field;
import java.lang.reflect.Modifier;

public final class RTXSettingsScreen extends OptionsSubScreen {

        private static final Component TITLE = Component.literal("RTX 设置");
        private final Screen parentScreen;
        private int pendingReflexMode;

        private int pendingRRMode;
        private int pendingCustomUpscalePercent;
        // 2026-12-05：降噪器选择（0 = DLSS RR / 1 = NRD 实验 / 2 = 关闭未降噪）。
        private int pendingDenoiserMode;
        // 2026-12-29：ReSTIR PT Enhanced 近中场 GI（0 = 关 / 1 = 标准 / 2 = 极致）。
        private int pendingRestirPtGiMode;

        private int pendingGiBounces;
        private int pendingAoNearSamples;
        private int pendingVolumetricRestir;
        private int pendingAoMidSamples;
        private int pendingSunShadowSamples;
        private int pendingLocalLightRisCandidates;
        private int pendingLocalLightAreaSamples;
        private int pendingWaterReflectionInterval;
        private int pendingGlossyFullDistance;
        private int pendingDynamicRtasInterval;
        private int pendingMaxRtParticles;
        private float pendingRtSpp;

        private float pendingNoDirectLightAmbient;

        private float pendingPOMDepth;
        private boolean pendingPOMSharp;
        private float pendingMaterialReflectCausticStrength;

        // 2026-11-02 屏幕空间降级链（单位：区块；0 = 关）
        private float pendingSsptRange;
        private float pendingSsrRange;

        // 2026-11-03 RT 光泽射线总开关（出厂 true）
        private boolean pendingRtGlossy;

        private int pendingGiNearRate;
        private boolean pendingGlossyRoughLod;

        private final float[] pendingUeCloud = RTXSettingsConfig.getUeCloudAll();

        private final String[] UE_CLOUD_LABELS = {
                        "多散射 octaves", "  每阶贡献", "  每阶遮蔽", "散射亮度补偿",
                        "地面反照贡献", "云环境光遮蔽", "逐采样大气透射", "天气图频率倍率"
        };
        private final float[] UE_CLOUD_MIN = { 1.0f, 0.0f, 0.05f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
        private final float[] UE_CLOUD_MAX = { 3.0f, 1.0f, 1.00f, 3.0f, 1.0f, 4.0f, 2.0f, 4.0f };
        private final float[] UE_CLOUD_STEP = { 1.0f, 0.05f, 0.05f, 0.05f,
                        0.05f, 0.10f, 0.05f, 0.10f };

        private AbstractSliderButton makeUeCloudSlider(
                        int index,
                        String label,
                        float min,
                        float max,
                        float step) {
                return new AbstractSliderButton(
                                0,
                                0,
                                310,
                                20,
                                Component.empty(),
                                (this.pendingUeCloud[index] - min) / (max - min)) {

                        {
                                this.updateMessage();
                        }

                        private float snapped() {
                                final float raw = min + (float) this.value * (max - min);
                                final float snapped = Math.round(raw / step) * step;
                                return Math.max(min, Math.min(max, snapped));
                        }

                        @Override
                        protected void updateMessage() {
                                this.setMessage(
                                                Component.literal(
                                                                String.format(
                                                                                java.util.Locale.ROOT,
                                                                                "%s: %.2f",
                                                                                label,
                                                                                this.snapped())));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                final float value = this.snapped();

                                this.value = (value - min) / (max - min);

                                RTXSettingsScreen.this.pendingUeCloud[index] = value;

                                this.updateMessage();
                                });
                        }
                };
        }

        private boolean pendingTrueSubsurfaceScattering;
        private float pendingLocalLightMaxDistance;
        private float pendingLocalLightIntensity;
        private boolean pendingLocalLightShapeShadow;
        private float pendingDynamicLightIntensity;
        private boolean pendingBuiltinLodEnabled;
        private int pendingBuiltinLodDistanceChunks;
        private int pendingBuiltinLodQuality;
        private int pendingBuiltinLodNeuralMode;
        private RTXSettingsConfig.SolarPreset pendingSolarPreset;
        private float pendingSunDiffuseStrength;
        private float pendingSunDiskLuminance;
        private float pendingSunAngularDiameterDegrees;

        private float pendingAtmoRayleighScale;
        private float pendingAtmoMieDensityScale;
        private float pendingAtmoMieAnisotropy;
        private float pendingAtmoOzoneScale;
        private float pendingAtmoMultiScatterScale;
        private float pendingAtmoAerialPerspectiveScale;
        private float pendingAtmoNightAirglowScale;
        private float pendingRainSkyDimScale;
        private float pendingStarIntensity;
        private float pendingGalaxyScale;
        private float pendingGalaxyTiltDegrees;
        private float pendingGalaxyYawDegrees;
        private float pendingGalaxyMix;
        private float pendingAuroraBrightness;
        private float pendingAuroraFlowSpeed;
        private float pendingPowderStrength;
        private float pendingMoonLightFloor;
        private float pendingMoonDaylightDim;
        private float pendingFogShapeStrength;
        private float pendingFogDawnBoost;
        private float pendingCloudSunForwardScattering;
        private float pendingCloudSunReddening;
        private float pendingCloudTopStretch;
        private float pendingCloudDetileStrength;
        private float pendingCloudType;
        private float pendingCloudErosionScale;
        private float pendingCloudWeatherScale;
        private float pendingCloudSilver;
        private float pendingCloudViewDistance;

        private boolean pendingCloudEnabled;
        private float pendingCloudBottom;
        private float pendingCloudThickness;
        private float pendingCloudCoverage;
        private float pendingCloudDensity;
        private float pendingCloudDetailStrength;

        private int pendingCloudQuality;
        private float pendingCloudSize;
        private float pendingCloudDistribution;
        private float pendingCloudBaseFeather;
        private float pendingCloudSunlightStrength;
        private float msPhiIntensity;
        private float msPhiDepthPow;
        private float msPhiDepthBias;
        private float msOctaveStrength;
        private float msAdaptiveLightRange;
        private float msFarFadeDistance;

        private float phiBoundaryConfidence;
        private float phiMsBuildScale;
        private float phiCompress;
        private float phiConeRatio;

        private float shapeBottomSmoothHeight;
        private float shapeBottomSmoothPow;
        private float shapeTwoTierThreshold;
        private float shapeLightErosion;
        private float moonStrength;
        private float moonPhase;

        private float shapeDetailScale;
        private float shapeDetailContrast;
        private float shapeProfileCurve;

        private float ambTopMul;
        private float ambBottomMul;
        private float ambSunSide;
        private float ambHueFollow;
        private float cloudGroundAlbedo;
        private float cloudGroundBounce;
        private float cloudSunlightResidual;
        private float cloudPhaseFloor;
        private float ms2ScatterTint;
        private float ms2Octaves;
        private float ms2Attenuation;
        private float ms2Eccentricity;
        private float profileType;
        private float profileTypeSpread;
        private float wispyStrength;
        private float wispyEdgeWidth;
        private float wispyReach;
        private float wispyTopHeight;
        private float cloudSkyVisibilityStrength;
        private float cloudSkyVisibilitySteps;
        private float cloudTemporalDampStrength;
        private float cloudBottomOcclusion;
        private float fogExtrasDynamicLightStrength;
        private float fogExtrasGroundAnchorStrength;
        private float fogExtrasSkyAmbientStrength;
        private float fogExtrasTemporalJitterStrength;
        private boolean pendingFogGroundMistEnabled;
        private float pendingFogGroundMistHeight;
        private float pendingFogGroundMistExtinction;
        private float pendingFogGroundMistDistance;
        private float pendingFogGroundMistSpeed;
        private boolean pendingCloudGapEnabled;
        private float pendingCloudGapStrength;
        private float pendingCloudGapWidth;
        private float pendingRainRippleSize;
        private float pendingRainRippleStrength;
        private float pendingPuddleRippleStrength;
        private float pendingFogCurlStrength;
        private float pendingFogTintR;
        private float pendingFogTintG;
        private float pendingFogTintB;
        private float pendingCloudAerialStrength;
        private float pendingCloudStormDarkness;
        private float pendingCloudLightningStrength;
        private float pendingCloudSunsetWarmth;
        private float pendingCloudWeatherCoupling;
        private float pendingCloudPowderEffect;
        private float pendingCloudSilverSpread;
        private float pendingCloudSharpness;
        private float pendingCloudBaseErosion;
        private float groundAerialStrength;
        private float groundAerialOcclusion;
        private boolean msTwoTierStep;
        private boolean msMeanReproject;
        private float wpCrestBacklit;
        private float wpCausticDispersion;
        private float wpCausticDepthDiffusion;
        private boolean wpPhysicalPhase;

        private float waterWaveCalibration;
        private float waterWaveStrength;
        private float waterWaveBlend;
        private float waterReflectCausticStrength;
        private float waterSimSpongeWidth;
        private float waterSimGaussianSource;
        private float waterSimDampingScale;
        private float waterSimPropagationSpeed;
        private float waterSimRainRippleScale;
        private float waterSssNonlinear;
        private float waterSssBoost;
        private float waterSssPhaseG;
        private float waterSssStrength;
        private float waterWaveLengthScale;
        private float waterWaveDirection;
        private float waterWaveCrestSharpness;
        private float waterWaveWarpStrength;
        private float waterWaveSpacing;
        private float waterWaveFoam;
        private float waterWaveSpray;
        private boolean waterFftEnabled;
        private float waterFftAmplitude;
        private float waterFftChoppiness;
        private float waterFftTilePeriod;
        private float waterFftDetail;
        private float waterFftSwellWeight;
        private float waterFftDetailWeight;
        private float waterFftWindSpeed;
        // 2026-11-22 统一风场（「风场」折叠组，CameraUBO.windParams）
        private float windAngleDeg;
        private float windStrength;
        private float windGust;
        private int postTonemapMode;
        private float postExposureStrength;
        private float postContrast;
        private int postContrastCurve;
        private float postSaturation;
        private float postGamma;
        private int postMirrorBounceCount;
        private int postTlasCullDistance;
        private int postTlasFrustumCullMargin;
        private int postRrFarCloudDistance;
        private float postBloomStrength;
        private float postSharpenStrength;

        private float postGainR = 1.0f;
        private float postGainG = 1.0f;
        private float postGainB = 1.0f;

        // 2026-11-29 色彩管理（后处理页「色彩管理」组）
        private float colorManageKelvin = 6500.0f;
        private float colorManageTint = 0.0f;
        private float hdrReferenceWhiteNits = 203.0f;
        private float hdrPeakNits = 1000.0f;
        private float gamutCompress = 0.0f;
        private float postDitherScale = 1.0f;

        // 2026-12-09 镜头与后处理效果（开关制）
        private boolean camFxDofEnabled = false;
        private boolean camFxMotionBlurEnabled = false;
        private boolean camFxAberrationEnabled = true;
        private boolean camFxHeatHazeEnabled = true;
        private boolean camFxWetLensEnabled = true;
        private boolean camFxLensFlareEnabled = true;
        private boolean camFxLensDirtEnabled = true;
        private boolean camFxFilmGrainEnabled = true;

        // 2026-11-30：后处理页上半部分（色调映射 / 快速调整 / 色彩管理 / 曝光补偿）
        // 改为「拖动即下发」——与「精细分级」同一条口径，tick() 里逐帧比对快照，
        // 变了才发；「应用」仍只负责把值写进存档。下面三个字段只是上一次已下发的快照，
        // 不参与存档。
        private boolean postLivePrimed;
        private float[] postLiveSentParams;
        private int postLiveSentCurve;
        private float postLiveSentCompensation;
        private int postLiveSentCamFxMask = -1;

        private boolean pendingFogEnabled;
        private float pendingFogDensity;
        private float pendingFogHeight;
        private float pendingFogScaleHeight;
        private float pendingFogAnisotropy;
        private float pendingFogSunStrength;
        private float pendingFogAmbientStrength;
        private float pendingFogMaxDistance;
        private float pendingFogStartDistance;
        private int pendingFogSunSteps;
        private float pendingFogRainBoost;
        private boolean pendingGodRayEnabled;
        private int pendingGodRaySteps;
        private int pendingGodRayOcclusionSamples;
        private float pendingGodRayIntensity;
        private float pendingGodRayReprojection;
        private float pendingRainOpacity;
        private float pendingRainStreakLength;
        private float pendingRainBrightness;
        private float pendingRainWidth;
        private float pendingRainDensityScale;
        private float pendingSnowSize;
        private float pendingSnowDensity;
        private float pendingSnowOpacity;
        private float pendingSnowBrightness;
        private float pendingSnowFallSpeed;
        private float pendingSnowSway;
        private boolean pendingRainWallEnabled;
        private float pendingRainWallWetness;
        private float pendingRainWallDripDensity;
        private float pendingRainWallDripSpeed;
        private float pendingRainWallDripSize;
        private float pendingRainWallDripBump;
        private float pendingRainWallDistance;

        private float pendingWaterStyleWaveScale;
        private float pendingWaterStyleWaveSpeed;
        private float pendingWaterStyleSwellScale;
        private float pendingWaterStyleMidScale;
        private float pendingWaterStyleFineScale;
        private float pendingWaterStyleTintMix;
        private float pendingWaterStyleDensityScale;
        private float pendingWaterStyleCausticStrength;

        private boolean pendingHDR;

        // 2026-11-28 步骤0（HDR 可观测性）：HDR 行下方的实时状态条（读 C++ 位域）。
        private Button hdrStatusLine;

        private boolean pendingAutoExposureEnabled;
        private float pendingAutoExposureCompensation;

        private boolean pendingFGFrameSync;

        private boolean pendingFGRefreshCap;

        private boolean pendingSLDevPlugins;

        private boolean pendingSerEnabled;

        private int pendingMotionVectors;

        private int pendingFGMultiplier;

        private int pendingFGBaseFrameLimit;

        private boolean pendingArmorMetal;

        private boolean pendingCloudFadeFollowsRrMode;

        private boolean pendingCloudDensityRandomEnabled;
        private float pendingCloudDensityRandomMin;

        private int pendingCloudResFloorPercent;
        private float pendingCloudFarBandSplitDistance;
        private float pendingYunjingBand = RTXSettingsConfig.getYunjingFarBandDistance();
        private float pendingCloudFogCoupling;
        private float pendingFogNeuralMsStrength;
        private float pendingCloudVirgaStrength;
        private float pendingCloudAlpenglowContrast;
        private float pendingCloudDriftSpeedMul;
        private boolean pendingCirrusEnabled;
        private float pendingCirrusAltitude;
        private float pendingCirrusCoverageBias;
        private float pendingCirrusDensity;
        private float pendingCirrusScale;
        private float pendingCirrusStretch;
        private float pendingCirrusSpeed;
        private float pendingCirrusBrightness;
        private float[] pendingYunjing = RTXSettingsConfig.getYunjing();
        private float[] lastYunjing = RTXSettingsConfig.yunjingPreset(4);
        private transient float[] beforeCloudLayout;
        private int pendingCloudMorphMode;
        private int pendingDynamicSkyCloudMode;
        private int pendingSkyWeatherPreset;
        private int pendingSkyWeatherMinutes;
        private float pendingUdwTransitionSeconds;
        private float pendingCloudAnvilStrength;
        private float pendingCloudWaveDeckStrength;
        private float pendingCloudSh1Strength;
        private float pendingCloudMieOpticsStrength;
        private float pendingCloudCrepuscularStrength;
        private float pendingCloudOrographicStrength;
        private float pendingCloudTurbulenceBoil;
        private float pendingCloudConvectionSpeed;
        private int pendingCloudTemporalMode;
        private float pendingCloudClusterBreakup;
        private float pendingCloudCurvature;
        private float pendingCloudBacklitSilverLining;
        private float pendingCloudOnlineResidual;
        private float pendingCloudFarStepDensity;
        private float pendingCloudNeuralSrStrength;


        private int pendingGiRoulette;
        private int pendingPathGuiding;

        private int pendingMotionDebugView;

        private int pendingDirectLightMode;
        private int pendingIndirectMode;
        private int pendingSparseRatePercent;

        private final java.util.Set<String> expandedGroups = new java.util.HashSet<>();
        private String activeGroup = "";
        private final java.util.Map<Integer, Double> pageScroll = new java.util.HashMap<>();

        private static final int PAGE_HUB = -1;
        private static final int PAGE_UPSCALER = 0;
        private static final int PAGE_SKY = 2;
        private static final int PAGE_CLOUD = 3;
        private static final int PAGE_FOG = 4;
        private static final int PAGE_WATER = 6;
        private static final int PAGE_POST = 8;

        // 2026-12-10 P1：原「收起/展开」组改为独立入口页。
        private static final int PAGE_ADV_UPSCALER = 20;
        private static final int PAGE_ADV_SKY = 21;
        private static final int PAGE_CIRRUS = 22;

        private static final int PAGE_ADV_CLOUD = 23;
        private static final int PAGE_ADV_FOG = 24;
        private static final int PAGE_ADV_WATER = 25;

        private static final int PAGE_ADV_COLOR_GRADE = 27;
        private static final int PAGE_ADV_GATES = 28;

        private int page = PAGE_HUB;

        private int section = PAGE_HUB;

        public RTXSettingsScreen(
                        Screen lastScreen,
                        Options options) {
                super(
                                lastScreen,
                                options,
                                TITLE);

                this.parentScreen = lastScreen;

                this.pendingReflexMode = RTXSettingsConfig.getReflexMode();

                this.pendingRRMode = RTXSettingsConfig.getRRMode();
                this.pendingCustomUpscalePercent = RTXSettingsConfig.getCustomUpscalePercent();
                this.pendingDenoiserMode = RTXSettingsConfig.getDenoiserMode();
                this.pendingRestirPtGiMode = RTXSettingsConfig.getRestirPtGiMode();

                this.pendingGiBounces = RTXSettingsConfig.getPerformanceSettings().giBounces();
                RTXSettingsConfig.PerformanceSettings performance = RTXSettingsConfig.getPerformanceSettings();
                this.pendingAoNearSamples = performance.aoNearSamples();
                this.pendingVolumetricRestir = performance.volumetricRestir();
                this.pendingAoMidSamples = performance.aoMidSamples();
                this.pendingSunShadowSamples = performance.sunShadowSamples();
                this.pendingLocalLightRisCandidates = performance.localLightRisCandidates();
                this.pendingLocalLightAreaSamples = performance.localLightAreaSamples();
                this.pendingWaterReflectionInterval = performance.waterReflectionInterval();
                this.pendingGlossyFullDistance = performance.glossyFullDistance();
                this.pendingDynamicRtasInterval = performance.dynamicRtasInterval();
                this.pendingMaxRtParticles = performance.maxRtParticles();
                this.pendingRtSpp = performance.rtSpp();

                this.pendingNoDirectLightAmbient = RTXSettingsConfig.getNoDirectLightAmbient();

                this.pendingPOMDepth = RTXSettingsConfig.getPOMDepth();

                this.pendingPOMSharp = RTXSettingsConfig.isPOMSharp();

                this.pendingMaterialReflectCausticStrength =
                                RTXSettingsConfig.getMaterialReflectCausticStrength();

                this.pendingSsptRange = RTXSettingsConfig.getSsptRange();

                this.pendingSsrRange = RTXSettingsConfig.getSsrRange();

                this.pendingRtGlossy = RTXSettingsConfig.isRTGlossyEnabled();

                // 2026-11-07：改读存档（原来读 native，native 没有持久化 ⇒ 重启即回默认）
                this.pendingGiNearRate = RTXSettingsConfig.getGiNearRate();

                this.pendingGlossyRoughLod = RTXSettingsConfig.isGlossyRoughLod();

                this.pendingTrueSubsurfaceScattering = RTXSettingsConfig.isTrueSubsurfaceScattering();

                this.pendingLocalLightMaxDistance = RTXSettingsConfig.getLocalLightMaxDistance();

                this.pendingLocalLightIntensity = RTXSettingsConfig.getLocalLightIntensity();

                this.pendingLocalLightShapeShadow = NativeVulkan.isLoaded()
                                ? NativeVulkan.getLocalLightShapeShadow()
                                : RTXSettingsConfig.isLocalLightShapeShadowEnabled();

                this.pendingDynamicLightIntensity = RTXSettingsConfig.getDynamicLightIntensity();
                this.pendingBuiltinLodEnabled = RTXSettingsConfig.isBuiltinLodEnabled();
                this.pendingBuiltinLodDistanceChunks = RTXSettingsConfig.getBuiltinLodDistanceChunks();
                this.pendingBuiltinLodQuality = RTXSettingsConfig.getBuiltinLodQuality();
                this.pendingBuiltinLodNeuralMode = RTXSettingsConfig.getBuiltinLodNeuralMode();

                RTXSettingsConfig.SunVisualSettings sunVisuals = RTXSettingsConfig.getSunVisualSettings();
                this.pendingSolarPreset = sunVisuals.preset();
                this.pendingSunDiffuseStrength = sunVisuals.diffuseStrength();
                this.pendingSunDiskLuminance = sunVisuals.diskLuminance();
                this.pendingSunAngularDiameterDegrees = sunVisuals.angularDiameterDegrees();

                RTXSettingsConfig.PhysicalAtmosphereSettings atmo = RTXSettingsConfig.getPhysicalAtmosphereSettings();
                this.pendingAtmoRayleighScale = atmo.rayleighScale();
                this.pendingAtmoMieDensityScale = atmo.mieDensityScale();
                this.pendingAtmoMieAnisotropy = atmo.mieAnisotropy();
                this.pendingAtmoOzoneScale = atmo.ozoneScale();
                this.pendingAtmoMultiScatterScale = atmo.multiScatterScale();
                this.pendingAtmoAerialPerspectiveScale = atmo.aerialPerspectiveScale();
                this.pendingAtmoNightAirglowScale = atmo.nightAirglowScale();
                this.pendingRainSkyDimScale = atmo.rainSkyDimScale();
                this.pendingStarIntensity = atmo.starIntensity();
                this.pendingMoonLightFloor = RTXSettingsConfig.getMoonLightFloor();
                this.pendingMoonDaylightDim = RTXSettingsConfig.getMoonDaylightDim();
                this.pendingFogShapeStrength = RTXSettingsConfig.getFogShapeStrength();
                this.pendingFogDawnBoost = RTXSettingsConfig.getFogDawnBoost();
                this.pendingPowderStrength = RTXSettingsConfig.getPowderStrength();
                this.pendingAuroraBrightness = RTXSettingsConfig.getAuroraBrightness();
                this.pendingAuroraFlowSpeed = RTXSettingsConfig.getAuroraFlowSpeed();
                this.pendingCloudSunForwardScattering = RTXSettingsConfig.getCloudSunForwardScattering();
                this.pendingCloudSunReddening = RTXSettingsConfig.getCloudSunReddening();
                this.pendingCloudTopStretch = RTXSettingsConfig.getCloudTopStretch();
                this.pendingCloudDetileStrength = RTXSettingsConfig.getCloudDetileStrength();
                this.pendingCloudType = RTXSettingsConfig.getCloudType();
                this.pendingCloudErosionScale = RTXSettingsConfig.getCloudErosionScale();
                this.pendingCloudWeatherScale = RTXSettingsConfig.getCloudWeatherScale();
                this.pendingCloudSilver = RTXSettingsConfig.getCloudSilver();
                this.pendingCloudViewDistance = RTXSettingsConfig.getCloudViewDistance();
                this.loadCloudMarchSettings(RTXSettingsConfig.getCloudMarchSettings());
                this.loadWaterParamsSettings(RTXSettingsConfig.getWaterParamsSettings());
                this.loadWaterWaveSettings(RTXSettingsConfig.getWaterWaveSettings());
                this.loadWaterSimWaveSettings(RTXSettingsConfig.getWaterSimWaveSettings());
                this.loadWaterWaveShapeSettings(RTXSettingsConfig.getWaterWaveShapeSettings());
                this.loadWaterWaveAflSettings(RTXSettingsConfig.getWaterWaveAflSettings());
                this.loadWaterSssSettings(RTXSettingsConfig.getWaterSssSettings());
                this.loadWaterFftSettings(RTXSettingsConfig.getWaterFftSettings());
                this.loadWindSettings(RTXSettingsConfig.getWindSettings());
                this.loadPostProcessingSettings(RTXSettingsConfig.getPostProcessingSettings());

                RTXSettingsConfig.CloudSettings clouds = RTXSettingsConfig.getCloudSettings();
                this.loadCloudSettings(clouds);
                this.loadCloudMsSettings(RTXSettingsConfig.getCloudMsSettings());
                this.loadCloudPhiSettings(RTXSettingsConfig.getCloudPhiSettings());
                this.loadCloudShapeSettings(RTXSettingsConfig.getCloudShapeSettings());
                this.loadCloudMoonSettings(RTXSettingsConfig.getCloudMoonSettings());
                this.loadCloudShape2Settings(RTXSettingsConfig.getCloudShape2Settings());
                this.loadCloudAmbientSettings(RTXSettingsConfig.getCloudAmbientSettings());
                this.loadCloudPhysicsSettings(RTXSettingsConfig.getCloudPhysicsSettings());
                this.loadCloudMs2Settings(RTXSettingsConfig.getCloudMs2Settings());
                this.loadCloudProfileSettings(RTXSettingsConfig.getCloudProfileSettings());
                this.loadCloudDetailSettings(RTXSettingsConfig.getCloudDetailSettings());
                this.loadCloudTemporalSettings(RTXSettingsConfig.getCloudTemporalSettings());

                this.loadFogExtrasSettings(RTXSettingsConfig.getFogExtrasSettings());

                RTXSettingsConfig.FogGroundMistSettings mist = RTXSettingsConfig.getFogGroundMistSettings();
                this.pendingFogGroundMistEnabled = mist.enabled();
                this.pendingFogGroundMistHeight = mist.height();
                this.pendingFogGroundMistExtinction = mist.extinction();
                this.pendingFogGroundMistDistance = mist.distance();
                this.pendingFogGroundMistSpeed = mist.speed();
                final RTXSettingsConfig.CloudGapSettings cloudGap = RTXSettingsConfig.getCloudGapSettings();
                this.pendingCloudGapEnabled = cloudGap.enabled();
                this.pendingCloudGapStrength = cloudGap.strength();
                this.pendingCloudGapWidth = cloudGap.width();
                final RTXSettingsConfig.RainRippleSettings ripple = RTXSettingsConfig.getRainRippleSettings();
                this.pendingRainRippleSize = ripple.size();
                this.pendingRainRippleStrength = ripple.strength();
                this.pendingPuddleRippleStrength = ripple.puddleStrength();
                final RTXSettingsConfig.FogOpticsSettings optics = RTXSettingsConfig.getFogOpticsSettings();
                this.pendingFogCurlStrength = optics.curlStrength();
                this.pendingFogTintR = optics.tintR();
                this.pendingFogTintG = optics.tintG();
                this.pendingFogTintB = optics.tintB();

                this.loadCloudAerialSettings(RTXSettingsConfig.getCloudAerialSettings());
                this.loadCloudWeatherStyleSettings(RTXSettingsConfig.getCloudWeatherStyleSettings());
                this.loadCloudLight2Settings(RTXSettingsConfig.getCloudLight2Settings());

                RTXSettingsConfig.VolumetricFogSettings fog = RTXSettingsConfig.getVolumetricFogSettings();
                this.pendingFogEnabled = fog.enabled();
                this.pendingFogDensity = fog.density();
                this.pendingFogHeight = fog.height();
                this.pendingFogScaleHeight = fog.scaleHeight();
                this.pendingFogAnisotropy = fog.anisotropy();
                this.pendingFogSunStrength = fog.sunStrength();
                this.pendingFogAmbientStrength = fog.ambientStrength();
                this.pendingFogMaxDistance = fog.maxDistance();
                this.pendingFogStartDistance = fog.startDistance();
                this.pendingFogSunSteps = fog.sunSteps();
                this.pendingFogRainBoost = fog.rainBoost();

                RTXSettingsConfig.VolumetricLightSettings godRays = RTXSettingsConfig.getVolumetricLightSettings();
                this.pendingGodRayEnabled = godRays.enabled();
                this.pendingGodRaySteps = godRays.steps();
                this.pendingGodRayOcclusionSamples = godRays.occlusionSamples();
                this.pendingGodRayIntensity = godRays.intensity();
                this.pendingGodRayReprojection = godRays.reprojection();

                RTXSettingsConfig.RainSettings rainLook = RTXSettingsConfig.getRainSettings();
                this.pendingRainOpacity = rainLook.opacity();
                this.pendingRainStreakLength = rainLook.streakLength();
                this.pendingRainBrightness = rainLook.brightness();
                this.pendingRainWidth = rainLook.width();
                this.pendingRainDensityScale = rainLook.densityScale();

                RTXSettingsConfig.SnowSettings snowLook = RTXSettingsConfig.getSnowSettings();
                this.pendingSnowSize = snowLook.sizeScale();
                this.pendingSnowDensity = snowLook.densityScale();
                this.pendingSnowOpacity = snowLook.opacity();
                this.pendingSnowBrightness = snowLook.brightness();
                this.pendingSnowFallSpeed = snowLook.fallSpeedScale();
                this.pendingSnowSway = snowLook.swayBlocks();

                RTXSettingsConfig.RainWallSettings rainWall = RTXSettingsConfig.getRainWallSettings();
                this.pendingRainWallEnabled = rainWall.enabled();
                this.pendingRainWallWetness = rainWall.wetness();
                this.pendingRainWallDripDensity = rainWall.dripDensity();
                this.pendingRainWallDripSpeed = rainWall.dripSpeed();
                this.pendingRainWallDripSize = rainWall.dripSize();
                this.pendingRainWallDripBump = rainWall.dripBump();
                this.pendingRainWallDistance = rainWall.distance();

                RTXSettingsConfig.GalaxySettings galaxy = RTXSettingsConfig.getGalaxySettings();
                this.pendingGalaxyScale = galaxy.scale();
                this.pendingGalaxyTiltDegrees = galaxy.tiltDegrees();
                this.pendingGalaxyYawDegrees = galaxy.yawDegrees();
                this.pendingGalaxyMix = galaxy.mix();

                RTXSettingsConfig.WaterStyleSettings waterStyle = RTXSettingsConfig.getWaterStyleSettings();
                this.pendingWaterStyleWaveScale = waterStyle.waveScale();
                this.pendingWaterStyleWaveSpeed = waterStyle.waveSpeed();
                this.pendingWaterStyleSwellScale = waterStyle.swellScale();
                this.pendingWaterStyleMidScale = waterStyle.midScale();
                this.pendingWaterStyleFineScale = waterStyle.fineScale();
                this.pendingWaterStyleTintMix = waterStyle.tintMix();
                this.pendingWaterStyleDensityScale = waterStyle.densityScale();
                this.pendingWaterStyleCausticStrength = waterStyle.causticStrength();

                this.pendingHDR = RTXSettingsConfig.isHDREnabled();

                this.pendingAutoExposureEnabled = RTXSettingsConfig.isAutoExposureEnabled();

                this.pendingAutoExposureCompensation = RTXSettingsConfig.getAutoExposureCompensation();

                this.pendingFGFrameSync = RTXSettingsConfig.isFGFrameSyncEnabled();

                this.pendingFGRefreshCap = RTXSettingsConfig.isFGRefreshCapEnabled();

                this.pendingSLDevPlugins = RTXSettingsConfig.isSLDevPluginsEnabled();

                this.pendingSerEnabled = RTXSettingsConfig.isSerEnabled();

                this.pendingMotionVectors = RTXSettingsConfig.getMotionVectorsEnabled();

                this.pendingFGMultiplier = RTXSettingsConfig.getFGMultiplier();

                this.pendingFGBaseFrameLimit = RTXSettingsConfig.getFGBaseFrameLimit();

                this.pendingArmorMetal = RTXSettingsConfig.isEntityArmorMetalEnabled();

                this.pendingCloudFadeFollowsRrMode = RTXSettingsConfig.isCloudFadeFollowsRrMode();
                this.pendingCloudDensityRandomEnabled = RTXSettingsConfig.isCloudDensityRandomEnabled();
                this.pendingCloudDensityRandomMin = RTXSettingsConfig.getCloudDensityRandomMin();
                this.pendingCloudResFloorPercent = RTXSettingsConfig.getCloudResFloorPercent();
                this.pendingCloudNeuralSrStrength = RTXSettingsConfig.getCloudNeuralSrStrength();
                this.pendingCloudFarBandSplitDistance = RTXSettingsConfig.getCloudFarBandSplitDistance();
                this.pendingCloudFogCoupling = RTXSettingsConfig.getCloudFogCoupling();
                this.pendingFogNeuralMsStrength = RTXSettingsConfig.getFogNeuralMsStrength();
                this.pendingCloudVirgaStrength = RTXSettingsConfig.getCloudVirgaStrength();
                this.pendingCloudAlpenglowContrast = RTXSettingsConfig.getCloudAlpenglowContrast();
                this.pendingCloudDriftSpeedMul = RTXSettingsConfig.getCloudDriftSpeedMul();
                this.loadCirrusSettings();
                this.pendingCloudMorphMode = RTXSettingsConfig.getCloudMorphMode();
                this.pendingDynamicSkyCloudMode = RTXSettingsConfig.getDynamicSkyCloudMode();
                this.pendingSkyWeatherPreset = RTXSettingsConfig.getSkyWeatherPreset();
                this.pendingSkyWeatherMinutes = RTXSettingsConfig.getSkyWeatherMinutes();
                this.pendingUdwTransitionSeconds = RTXSettingsConfig.getUdwTransitionSeconds();
                this.pendingCloudAnvilStrength = RTXSettingsConfig.getCloudAnvilStrength();
                this.pendingCloudWaveDeckStrength = RTXSettingsConfig.getCloudWaveDeckStrength();
                this.pendingCloudSh1Strength = RTXSettingsConfig.getCloudSh1Strength();
                this.pendingCloudMieOpticsStrength = RTXSettingsConfig.getCloudMieOpticsStrength();
                this.pendingCloudCrepuscularStrength = RTXSettingsConfig.getCloudCrepuscularStrength();
                this.pendingCloudOrographicStrength = RTXSettingsConfig.getCloudOrographicStrength();
                this.pendingCloudTurbulenceBoil = RTXSettingsConfig.getCloudTurbulenceBoil();
                this.pendingCloudConvectionSpeed = RTXSettingsConfig.getCloudConvectionSpeed();
                this.pendingCloudTemporalMode = RTXSettingsConfig.getCloudTemporalMode();
                this.pendingCloudClusterBreakup = RTXSettingsConfig.getCloudClusterBreakup();
                this.pendingCloudCurvature = RTXSettingsConfig.getCloudCurvature();
                this.pendingCloudBacklitSilverLining = RTXSettingsConfig.getCloudBacklitSilverLining();
                this.pendingCloudOnlineResidual = RTXSettingsConfig.getCloudOnlineResidual();
                this.pendingCloudFarStepDensity = RTXSettingsConfig.getCloudFarStepDensity();
                this.pendingGiRoulette = RTXSettingsConfig.getGiRoulette();
                this.pendingPathGuiding = RTXSettingsConfig.getPathGuiding();
                this.pendingMotionDebugView = RTXSettingsConfig.getMotionDebugView();
                this.pendingDirectLightMode = RTXSettingsConfig.getDirectLightMode();
                this.pendingIndirectMode = RTXSettingsConfig.getIndirectMode();
                this.pendingSparseRatePercent = RTXSettingsConfig.getSparseRatePercent();
                this.pendingColorDiagnosticMode = NativeVulkan.isLoaded()
                                ? NativeVulkan.getColorDiagnosticMode()
                                : 0;
                this.refreshCommittedButtonCaches();
        }

        @Override
        protected void addOptions() {

                this.activeGroup = "";
                this.hdrStatusLine = null;
                this.section = this.page;

                if (this.page == PAGE_HUB) {
                        this.section = PAGE_HUB;
                        this.addHubButtons();
                        this.addFooterButtons();
                        return;
                }

                // Only instantiate widgets belonging to the current category.
                int base = advancedPageBase(this.page);
                switch (base < 0 ? this.page : base) {
                        case PAGE_UPSCALER -> addPerformanceOptions();
                        case PAGE_SKY -> addSkyOptions();
                        case PAGE_CLOUD -> addCloudOptions();
                        case PAGE_FOG -> addWeatherOptions();
                        case PAGE_WATER -> addWaterOptions();
                        case PAGE_POST -> addPostOptions();
                }
                this.addFooterButtons();
        }

        private void addPerformanceOptions() {
                this.section = PAGE_UPSCALER;

                final boolean reflexAvailable = NativeVulkan.isLoaded()
                                && NativeVulkan.isReflexAvailable();

                final int currentMode = this.pendingReflexMode;

                CycleButton<Integer> reflexButton = CycleButton.builder(
                                mode -> {
                                        if (!reflexAvailable) {
                                                return Component.literal(
                                                                "不可用");
                                        }

                                        return switch (mode) {
                                                case 0 ->
                                                        Component.literal(
                                                                        "Off");

                                                case 1 ->
                                                        Component.literal(
                                                                        "On");

                                                case 2 ->
                                                        Component.literal(
                                                                        "On + Boost");

                                                default ->
                                                        Component.literal(
                                                                        "On");
                                        };
                                },
                                currentMode)
                                .withValues(
                                                0,
                                                1,
                                                2)
                                .create(
                                                Component.literal(
                                                                "Reflex 低延迟"),
                                                (button, mode) -> {

                                                        if (!reflexAvailable) {
                                                                return;
                                                        }

                                                        this.pendingReflexMode = mode;
                                                });

                reflexButton.active = reflexAvailable;

                this.group("帧生成与延迟");
                this.addOptionRow(
                                reflexButton);

                final int fgMultiplierMax = NativeVulkan.isLoaded()
                                ? NativeVulkan.getFGMultiplierMax()
                                : 2;

                CycleButton<Integer> fgMultiplierButton = CycleButton.builder(
                                multiplier -> Component.literal(
                                                multiplier == RTXSettingsConfig.FG_MULTIPLIER_OFF
                                                                ? "关"
                                                                : multiplier > fgMultiplierMax
                                                                                ? multiplier + "x（上限 "
                                                                                                + fgMultiplierMax + "x）"
                                                                                : multiplier + "x"),
                                this.pendingFGMultiplier)
                                .withValues(RTXSettingsConfig.FG_MULTIPLIER_OFF, 2, 3, 4, 6)
                                .create(
                                                Component.literal("帧生成倍增值"),
                                                (button, multiplier) -> this.pendingFGMultiplier = multiplier);

                this.addOptionRow(
                                fgMultiplierButton);

                final int displayRefreshHz = NativeVulkan.isLoaded()
                                ? NativeVulkan.getDisplayRefreshRateHz()
                                : 0;

                final int autoBaseHz = displayRefreshHz > 0
                                && this.pendingFGMultiplier > 0
                                                ? Math.max(1, displayRefreshHz / this.pendingFGMultiplier)
                                                : 0;

                final String reflexWarning = this.pendingReflexMode == 0
                                ? "（需 Reflex 开）"
                                : "";

                CycleButton<Integer> fgBaseLimitButton = CycleButton.builder(
                                fps -> {
                                        if (fps == RTXSettingsConfig.FG_BASE_LIMIT_AUTO) {
                                                return Component.literal(
                                                                autoBaseHz > 0
                                                                                ? "自动（" + autoBaseHz + "fps）"
                                                                                : "自动");
                                        }

                                        if (fps == RTXSettingsConfig.FG_BASE_LIMIT_OFF) {
                                                return Component.literal("关");
                                        }

                                        return Component.literal(
                                                        fps + "fps" + reflexWarning);
                                },
                                this.pendingFGBaseFrameLimit)
                                .withValues(
                                                RTXSettingsConfig.FG_BASE_LIMIT_AUTO,
                                                RTXSettingsConfig.FG_BASE_LIMIT_OFF,
                                                30,
                                                41,
                                                55,
                                                82,
                                                120,
                                                165,
                                                240,
                                                300)
                                .create(
                                                Component.literal("基础帧率上限"),
                                                (button, fps) -> this.pendingFGBaseFrameLimit = fps);

                this.addOptionRow(
                                fgBaseLimitButton);

                // 2026-11-21 精简批（顾问 §4.1）：FG 帧同步 / 按刷新率限制 / 运动矢量
                // 收进「高级选项」折叠；主界面保留帧生成倍增值 + 基础帧率上限。
                this.addPageLink(PAGE_ADV_UPSCALER);

                if (this.page == PAGE_ADV_UPSCALER) {
                        this.section = this.page;
                        this.group("帧同步与运动矢量");
                        CycleButton<Boolean> fgFrameSyncButton = CycleButton.builder(
                                        enabled -> Component.literal(
                                                        enabled ? "开" : "关"),
                                        this.pendingFGFrameSync)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("FG 帧同步"),
                                                        (button, enabled) -> this.pendingFGFrameSync = enabled);

                        this.addOptionRow(
                                        fgFrameSyncButton);

                        CycleButton<Boolean> fgRefreshCapButton = CycleButton.builder(
                                        enabled -> Component.literal(
                                                        enabled ? "开" : "关"),
                                        this.pendingFGRefreshCap)
                                        .withValues(true, false)
                                        .create(
                                                        Component.literal("按刷新率限制倍率"),
                                                        (button, enabled) -> this.pendingFGRefreshCap = enabled);

                        this.addOptionRow(
                                        fgRefreshCapButton);

                        // 2026-11-16 UI 审计：运动矢量是 DLSS 的输入（关闭后由 DLSS 自补相机
                        // 运动），从「光追性能」搬到这里，跟超分/帧生成放一起。
                        CycleButton<Boolean> motionVectorsButton = CycleButton.builder(
                                        enabled -> Component.literal(
                                                        enabled ? "开" : "关"),
                                        this.pendingMotionVectors != 0)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("运动矢量（关闭后由 DLSS 自补相机运动）"),
                                                        (button, enabled) -> this.pendingMotionVectors = enabled ? 1
                                                                        : 0);

                        this.addOptionRow(
                                        motionVectorsButton);

                        this.section = PAGE_UPSCALER;
                }

                // 「SL 调试 UI（dev 构建）」已移到「光追性能 → 高级 / 实验选项」折叠组。

                this.section = PAGE_UPSCALER;

                // 2026-11-21 精简批（顾问 §4.1）：原「光追性能」页整页并入「性能与超分」。
                // SER 二级 GI / SL 调试 UI / GI 轮盘等仍在下方「高级 / 实验选项」折叠组；
                // 「盔甲金属反射」移到「水面与材质」页的高级折叠。

                CycleButton<Integer> rrQualityButton = CycleButton.builder(
                                RTXSettingsScreen::qualityLabel,
                                this.pendingRRMode)
                                .withValues(
                                                RTXSettingsConfig.RR_MODE_PERFORMANCE,
                                                RTXSettingsConfig.RR_MODE_BALANCED,
                                                RTXSettingsConfig.RR_MODE_QUALITY,
                                                RTXSettingsConfig.RR_MODE_DLAA,
                                                RTXSettingsConfig.RR_MODE_ULTRA_PERFORMANCE)
                                .create(
                                                Component.literal("DLSS RR 光线重构档位"),
                                                (button, mode) -> this.pendingRRMode = mode);

                AbstractSliderButton customUpscaleSlider = new AbstractSliderButton(
                                0,
                                0,
                                310,
                                20,
                                Component.empty(),
                                customUpscaleToSlider(this.pendingCustomUpscalePercent)) {
                        {
                                this.updateMessage();
                        }

                        @Override
                        protected void updateMessage() {
                                final int pct = customUpscaleFromSlider(this.value);
                                this.setMessage(Component.literal(
                                                pct <= 0
                                                                ? "自定义超分: 跟随档位"
                                                                : "自定义超分: " + pct + "%"));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                final int pct = customUpscaleFromSlider(this.value);
                                this.value = customUpscaleToSlider(pct);
                                RTXSettingsScreen.this.pendingCustomUpscalePercent = pct;
                                });
                        }
                };

                this.group("");
                this.addOptionRow(rrQualityButton);
                this.addOptionRow(customUpscaleSlider);

                // 2026-12-05 / 2026-12-28：降噪器选择。四档都不会退回原版光栅化：
                //   DLSS RR = 现状；OIDN v3 = 开源跨卡光追时域降噪+超分（vk_oidn）；
                //   NRD = 实验（当前无全屏降噪输入，等价未降噪）；
                //   关闭 = 原始 1-spp RT 输出直接上屏（无降噪、无超分）。
                CycleButton<Integer> denoiserButton = CycleButton.builder(
                                value -> Component.literal(
                                                value == RTXSettingsConfig.DENOISER_MODE_DLSS_RR
                                                                ? "DLSS RR"
                                                                : (value == RTXSettingsConfig.DENOISER_MODE_OIDN3
                                                                                ? "OIDN v3（开源时域降噪/超分）"
                                                                                : (value == RTXSettingsConfig.DENOISER_MODE_NRD
                                                                                                ? "NRD（实验，暂等同未降噪）"
                                                                                                : "关闭（未降噪原始输出）"))),
                                this.pendingDenoiserMode)
                                .withValues(
                                                RTXSettingsConfig.DENOISER_MODE_DLSS_RR,
                                                RTXSettingsConfig.DENOISER_MODE_OIDN3,
                                                RTXSettingsConfig.DENOISER_MODE_NRD,
                                                RTXSettingsConfig.DENOISER_MODE_OFF)
                                .create(
                                                Component.literal("降噪器"),
                                                (button, mode) -> this.pendingDenoiserMode = mode);

                this.addOptionRow(denoiserButton);

                CycleButton<Integer> giBouncesButton = CycleButton.builder(
                                value -> Component.literal(
                                                value == 0 ? "关" : Integer.toString(value)),
                                this.pendingGiBounces)
                                .withValues(0, 1, 2, 3, 4, 6, 8)
                                .create(
                                                Component.literal("GI 跳数"),
                                                (button, value) -> this.pendingGiBounces = value);

                this.addOptionRow(giBouncesButton);

                // 2026-11-21 精简批：采样/间隔类性能项收进「高级选项」折叠。
                if (this.page == PAGE_ADV_UPSCALER) {
                        this.section = this.page;
                        this.group("光追采样");
                        this.addOptionRow(performanceButton("体积光 ReSTIR", pendingVolumetricRestir,
                                        List.of(0, 1), value -> pendingVolumetricRestir = value));
                        this.addOptionRow(performanceButton("RTAO 近距采样", pendingAoNearSamples,
                                        List.of(5, 0, 1, 2, 3, 4), value -> pendingAoNearSamples = value));
                        this.addOptionRow(performanceButton("RTAO 中距采样", pendingAoMidSamples,
                                        List.of(0, 1, 2), value -> pendingAoMidSamples = value));
                        this.addOptionRow(performanceButton("太阳阴影采样", pendingSunShadowSamples,
                                        List.of(1, 2), value -> pendingSunShadowSamples = value));
                        this.addOptionRow(performanceButton("局部光 RIS 候选", pendingLocalLightRisCandidates,
                                        List.of(1, 2, 4, 8, 16, 32), value -> pendingLocalLightRisCandidates = value));
                        this.addOptionRow(performanceButton("局部光区域采样", pendingLocalLightAreaSamples,
                                        List.of(1, 2), value -> pendingLocalLightAreaSamples = value));
                        this.addOptionRow(performanceButton("水面反射间隔", pendingWaterReflectionInterval,
                                        List.of(0, 1, 2, 4), value -> pendingWaterReflectionInterval = value));
                        this.addOptionRow(performanceButton("光泽全采样距离", pendingGlossyFullDistance,
                                        List.of(16, 32, 64, 96), value -> pendingGlossyFullDistance = value));
                        this.addOptionRow(performanceButton("动态 RTAS 间隔", pendingDynamicRtasInterval,
                                        List.of(1, 2, 4, 8), value -> pendingDynamicRtasInterval = value));
                        this.addOptionRow(performanceButton("RT 粒子上限", pendingMaxRtParticles,
                                        List.of(0, 64, 128, 256), value -> pendingMaxRtParticles = value));

                        this.section = PAGE_UPSCALER;
                }

                CycleButton<Float> rtSppButton = CycleButton.builder(
                                value -> Component.literal(
                                                value == Math.floor(value)
                                                                ? Integer.toString((int) (float) value) + " spp"
                                                                : value + " spp"),
                                this.pendingRtSpp)
                                .withValues(0.5f, 1.0f, 2.0f, 3.0f, 4.0f)
                                .create(
                                                Component.literal("每像素采样数 (spp)"),
                                                (button, value) -> this.pendingRtSpp = value);
                this.addOptionRow(rtSppButton);
                this.group("远景 LOD");
                this.addOptionRow(CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                this.pendingBuiltinLodEnabled)
                                .withValues(false, true)
                                .create(Component.literal("内置远景 LOD"),
                                                (button, value) -> this.pendingBuiltinLodEnabled = value));
                this.addOptionRow(CycleButton.builder(
                                chunks -> Component.literal(chunks + " 区块"),
                                this.pendingBuiltinLodDistanceChunks)
                                .withValues(32, 48, 64, 96, 128, 160, 192, 256, 320, 384, 448, 512, 640, 768, 896, 1024)
                                .create(Component.literal("远景 LOD 视距"),
                                                (button, value) -> this.pendingBuiltinLodDistanceChunks = value));
                this.addOptionRow(CycleButton.builder(
                                (Integer q) -> Component.literal(switch (q) {
                                        case 0 -> "最低 (DH)";
                                        case 1 -> "低 (DH)";
                                        case 2 -> "中 (DH默认)";
                                        case 3 -> "高 (DH)";
                                        default -> "极致 (DH)";
                                }),
                                this.pendingBuiltinLodQuality)
                                .withValues(0, 1, 2, 3, 4)
                                .create(Component.literal("远景 LOD 细节分级"),
                                                (button, value) -> this.pendingBuiltinLodQuality = value));
                this.addOptionRow(CycleButton.builder(
                                (Integer m) -> Component.literal(switch (m) {
                                        case 0 -> "关";
                                        case 1 -> "柔和 (50%)";
                                        case 2 -> "标准 (85%)";
                                        default -> "完全 (100%)";
                                }),
                                this.pendingBuiltinLodNeuralMode)
                                .withValues(0, 1, 2, 3)
                                .create(Component.literal("远景神经光照 (在线)"),
                                                (button, value) -> this.pendingBuiltinLodNeuralMode = value));

                // =====================================================
                // 2026-11-16 UI 审计：A/B 闸与调试开关默认收起。
                //
                // 这些项此前以「名称(1=开)」的形式直接排在玩家预算项后面，
                // 既看不懂又容易被误触（关掉 GI 轮盘 = 退回全弹射）。
                // 现在统一进这个折叠组，默认关；状态是界面级静态字段，不写存档。
                // =====================================================
                this.addPageLink(PAGE_ADV_GATES);

                if (this.page == PAGE_ADV_GATES) {
                        this.section = this.page;

                        CycleButton<Boolean> serButton = CycleButton.builder(
                                        enabled -> Component.literal(
                                                        enabled ? "开（重启后生效）" : "关（重启后生效）"),
                                        this.pendingSerEnabled)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("SER 二级 GI"),
                                                        (button, enabled) -> this.pendingSerEnabled = enabled);

                        this.addOptionRow(serButton);

                        CycleButton<Boolean> slDevPluginsButton = CycleButton.builder(
                                        enabled -> Component.literal(
                                                        enabled ? "开（重启生效）" : "关"),
                                        this.pendingSLDevPlugins)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("SL 调试 UI（dev 构建）"),
                                                        (button, enabled) -> this.pendingSLDevPlugins = enabled);

                        this.addOptionRow(slDevPluginsButton);

                        this.addOptionRow(performanceButton("GI 俄罗斯轮盘", pendingGiRoulette,
                                        List.of(0, 1), value -> pendingGiRoulette = value));
                        this.addOptionRow(CycleButton.builder(
                                        mode -> Component.literal(switch (mode) {
                                                case 1 -> "画质 V3";
                                                case 2 -> "引导热图";
                                                case 3 -> "性能 V4";
                                                default -> "关";
                                        }), this.pendingPathGuiding)
                                        .withValues(0, 1, 3, 2)
                                        .create(Component.literal("GI 路径引导（实验）"),
                                                (button, mode) -> this.pendingPathGuiding = mode));
                        this.addOptionRow(performanceButton("直接光采样（RTXDI 复用）", pendingDirectLightMode,
                                        List.of(0, 1), value -> pendingDirectLightMode = value));
                        this.addOptionRow(performanceButton("间接光模式（SHaRC，需重启）", pendingIndirectMode,
                                        List.of(0, 1), value -> pendingIndirectMode = value));
                        this.addOptionRow(performanceButton("稀疏渲染采样率 %", pendingSparseRatePercent,
                                        List.of(0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100),
                                        value -> pendingSparseRatePercent = value));
                        this.addOptionRow(performanceButton("MV 调试图", pendingMotionDebugView,
                                        List.of(0, 1, 2), value -> pendingMotionDebugView = value));

                        this.section = PAGE_UPSCALER;
                }

                this.section = PAGE_UPSCALER;

                // 剔除与分辨率（2026-11-21 精简批：原「性能与剔除」页并入「性能与超分」高级折叠）
                if (this.page == PAGE_ADV_UPSCALER) {
                        this.section = this.page;
                        this.group("剔除与远景");
                        this.addOptionRow(cloudSliderWithZero("TLAS剔除距离", 0, 320, 32,
                                        postTlasCullDistance, "%.0f 格", "自动",
                                        value -> postTlasCullDistance = (int) (float) value));
                        this.addOptionRow(cloudSliderWithZero("TLAS视锥剔除边距", 0, 96, 8,
                                        postTlasFrustumCullMargin, "%.0f 格", "关",
                                        value -> postTlasFrustumCullMargin = (int) (float) value));
                        this.addOptionRow(cloudSliderWithZero("远云RR引导距离", 0, 20000, 250,
                                        postRrFarCloudDistance, "%.0f 格", "关",
                                        value -> postRrFarCloudDistance = (int) (float) value));
                        // 「云分辨率下限」与体积云页的「云渲染清晰度」是同一个值，重复入口已移除。

                        this.section = PAGE_UPSCALER;
                }

                this.section = PAGE_UPSCALER;
                // 2026-11-02 屏幕空间降级链（走 G-buffer；两项默认都是 0 = 关）
                // SSPT：射程 0..12 区块，屏幕空间路径追踪替换该半径内的间接光项
                // SSR ：射程上限 0..64 区块，硬性下限 12 —— 只有"RT 镜面命中距离
                // > 12 区块"的像素才允许被 SSR 接手（判据在 ss_hybrid.comp）
                this.group("屏幕空间追踪");
                this.addOptionRow(cloudSlider("SSPT 射程（0=关）", 0.0, 12.0, 1.0,
                                this.pendingSsptRange, "%.0f 区块",
                                value -> this.pendingSsptRange = (float) value));
                this.addOptionRow(cloudSlider("SSR 射程（0=关，最低 12）", 0.0, 64.0, 1.0,
                                this.pendingSsrRange, "%.0f 区块",
                                value -> this.pendingSsrRange = (float) value));

                // 2026-11-03：RT 光泽射线总开关。关 = 镜面只由 SSR（远场）/ SSPT（射程内）
                // 提供，对应的 RT 反射射线整段不再发射（这是"仅 SSPT + RTAO"的入口）。
                CycleButton<Boolean> rtGlossyButton = CycleButton.builder(
                                enabled -> Component.literal(
                                                enabled ? "开（RT 射线）" : "关（仅屏幕空间）"),
                                this.pendingRtGlossy)
                                .withValues(true, false)
                                .create(
                                                Component.literal("RT 光泽反射"),
                                                (button, enabled) -> this.pendingRtGlossy = enabled);

                this.addOptionRow(rtGlossyButton);

                CycleButton<Integer> restirPtGiButton = CycleButton.builder(
                                mode -> Component.literal(
                                                mode == RTXSettingsConfig.RESTIR_PT_GI_OFF
                                                                ? "关（默认 STGI）"
                                                                : (mode == RTXSettingsConfig.RESTIR_PT_GI_BALANCED
                                                                                ? "开（标准 Balanced）"
                                                                                : "开（极致 Ultra）")),
                                this.pendingRestirPtGiMode)
                                .withValues(
                                                RTXSettingsConfig.RESTIR_PT_GI_OFF,
                                                RTXSettingsConfig.RESTIR_PT_GI_BALANCED,
                                                RTXSettingsConfig.RESTIR_PT_GI_ULTRA)
                                .create(
                                                Component.literal("ReSTIR PT 间接光"),
                                                (button, mode) -> this.pendingRestirPtGiMode = mode);

                this.addOptionRow(restirPtGiButton);

                if (this.page == PAGE_ADV_UPSCALER) {
                        this.section = this.page;
                        this.group("采样与更新");
                        CycleButton<Integer> giNearRateButton = CycleButton.builder(
                                        level -> Component.literal(
                                                        level == 0 ? "全速"
                                                                        : (level == 1 ? "半速" : "四分之一")),
                                        this.pendingGiNearRate)
                                        .withValues(0, 1, 2)
                                        .create(
                                                        Component.literal("GI 近场采样"),
                                                        (button, level) -> this.pendingGiNearRate = level);

                        this.addOptionRow(
                                        giNearRateButton);

                        CycleButton<Boolean> glossyRoughLodButton = CycleButton.builder(
                                        enabled -> Component.literal(
                                                        enabled ? "按粗糙度降速" : "全速"),
                                        this.pendingGlossyRoughLod)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("光泽采样"),
                                                        (button, enabled) -> this.pendingGlossyRoughLod = enabled);

                        this.addOptionRow(
                                        glossyRoughLodButton);

                        this.section = PAGE_UPSCALER;
                }
        }

        private void addSkyOptions() {
                this.section = PAGE_SKY;

                this.addOptionRow(this.presetCycle("光照风格",
                                new String[] { "写实 · 清澈", "暖调 · 轻霾", "高原 · 深蓝", "暗夜 · 星海" },
                                this::applyLightStylePreset, this.lightStyleIndex));
                this.group("大气散射");
                this.addOptionRow(cloudSlider("雾霾密度", 0.10, 4.00, 0.05,
                                pendingAtmoMieDensityScale, "%.2f",
                                value -> pendingAtmoMieDensityScale = (float) value));
                this.addOptionRow(cloudSlider("雾霾前向聚散", 0.50, 0.92, 0.01,
                                pendingAtmoMieAnisotropy, "%.2f", value -> pendingAtmoMieAnisotropy = (float) value));
                this.addOptionRow(cloudSlider("臭氧吸收强度", 0.00, 2.50, 0.05,
                                pendingAtmoOzoneScale, "%.2f", value -> pendingAtmoOzoneScale = (float) value));
                this.addOptionRow(cloudSlider("空气透视距离倍率", 0.00, 3.00, 0.05,
                                pendingAtmoAerialPerspectiveScale, "%.2f",
                                value -> pendingAtmoAerialPerspectiveScale = (float) value));
                this.addPageLink(PAGE_ADV_SKY);

                if (this.page == PAGE_ADV_SKY) {
                        this.section = this.page;
                        this.group("大气与天气");
                        this.addOptionRow(cloudSlider("瑞利大气密度", 0.50, 2.00, 0.05,
                                        pendingAtmoRayleighScale, "%.2f",
                                        value -> pendingAtmoRayleighScale = (float) value));
                        this.addOptionRow(cloudSlider("多重散射强度", 0.00, 2.00, 0.05,
                                        pendingAtmoMultiScatterScale, "%.2f",
                                        value -> pendingAtmoMultiScatterScale = (float) value));
                        this.addOptionRow(cloudSlider("夜空气辉亮度", 0.00, 3.00, 0.05,
                                        pendingAtmoNightAirglowScale, "%.2f",
                                        value -> pendingAtmoNightAirglowScale = (float) value));
                        this.addOptionRow(cloudSlider("雨天天空压暗", 0.00, 2.00, 0.05,
                                        pendingRainSkyDimScale, "%.2f",
                                        value -> pendingRainSkyDimScale = (float) value));
                        this.addOptionRow(cloudSlider("地面遮挡衰减", 0.00, 1.00, 0.05,
                                        groundAerialOcclusion, "%.2f", value -> groundAerialOcclusion = (float) value));
                        this.group("月光与极光");
                        this.addOptionRow(cloudSlider("新月月光", 0.0, 1.0, 0.05,
                                        pendingMoonLightFloor, "%.2f", value -> pendingMoonLightFloor = (float) value));
                        this.addOptionRow(cloudSlider("白天月亮亮度", 0.0, 1.0, 0.05,
                                        pendingMoonDaylightDim, "%.2f",
                                        value -> pendingMoonDaylightDim = (float) value));

                        this.section = PAGE_SKY;
                }

                // 2026-11-22 统一风场（折叠组，默认收起）：一条风向喂云/雾/水波
                // （批1），植物摇摆（批3）复用同一车道。出厂 30.5° = HP 云原方向，
                // 出厂时云/雾逐位不变、水波从 45° 转到与云同向。
                this.group("风向与风力");

                this.addOptionRow(cloudSlider("风向（从东顺时针）", 0.0, 360.0, 0.5,
                                windAngleDeg, "%.1f°", value -> windAngleDeg = (float) value));
                this.addOptionRow(cloudSlider("植物摇摆强度", 0.0, 2.0, 0.05,
                                windStrength, "%.2f", value -> windStrength = (float) value));
                this.addOptionRow(cloudSlider("阵风强度", 0.0, 1.0, 0.05,
                                windGust, "%.2f", value -> windGust = (float) value));

                this.section = PAGE_SKY;

                this.group("");
                this.addOptionRow(CycleButton.builder(
                                (RTXSettingsConfig.SolarPreset preset) -> Component.literal(switch (preset) {
                                        case TROPIC_OF_CANCER -> "北回归线（66.56°）";
                                        case EQUATOR -> "赤道（90°）";
                                        case TROPIC_OF_CAPRICORN -> "南回归线（66.56°）";
                                }), pendingSolarPreset)
                                .withValues(RTXSettingsConfig.SolarPreset.values())
                                .create(Component.literal("正午太阳高度角"), (button, preset) -> pendingSolarPreset = preset));
                this.addOptionRow(cloudSlider("太阳光漫反射强度", 0.0, 4.0, 0.05,
                                pendingSunDiffuseStrength, "%.2f×", value -> pendingSunDiffuseStrength = (float) value));
                this.addOptionRow(cloudSlider("太阳圆盘亮度", 0.0, 4.0, 0.05,
                                pendingSunDiskLuminance, "%.2f", value -> pendingSunDiskLuminance = (float) value));
                this.addOptionRow(cloudSlider("太阳角直径（度）", 0.20, 2.00, 0.01,
                                pendingSunAngularDiameterDegrees, "%.2f",
                                value -> pendingSunAngularDiameterDegrees = (float) value));
                this.addOptionRow(cloudSlider("星空亮度", 0.0, 2.0, 0.05,
                                pendingStarIntensity, "%.2f", value -> pendingStarIntensity = (float) value));
                this.addOptionRow(cloudSlider("极光亮度", 0.0, 3.0, 0.05,
                                pendingAuroraBrightness, "%.2f", value -> pendingAuroraBrightness = (float) value));

                if (this.page == PAGE_ADV_SKY) {
                        this.section = this.page;
                        this.group("月光与极光");
                        this.addOptionRow(cloudSlider("极光流动速度", 0.0, 4.0, 0.05,
                                        pendingAuroraFlowSpeed, "%.2f",
                                        value -> pendingAuroraFlowSpeed = (float) value));
                        this.addOptionRow(cloudSlider("月光强度", 0.0, 3.0, 0.05,
                                        moonStrength, "%.2f", value -> moonStrength = (float) value));
                        this.addOptionRow(cloudSlider("月光相位", 0.0, 1.0, 0.05,
                                        moonPhase, "%.2f", value -> moonPhase = (float) value));

                        this.section = PAGE_SKY;
                }
        }

        private void addCirrusOptions() {
                this.section = PAGE_CIRRUS;
                this.group("高层平面卷云");
                this.addOptionRow(CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                this.pendingCirrusEnabled)
                                .withValues(false, true)
                                .create(Component.literal("高层卷云"),
                                                (button, enabled) -> this.pendingCirrusEnabled = enabled));
                this.group("高度与云量（至少高出云顶 3200 米）");
                this.addOptionRow(cloudSlider("最低高度", 5000, 18000, 100,
                                pendingCirrusAltitude, "%.0f 米", value -> pendingCirrusAltitude = (float) value));
                this.addOptionRow(cloudSlider("云量偏移", -1, 1, 0.05,
                                pendingCirrusCoverageBias, "%+.2f", value -> pendingCirrusCoverageBias = (float) value));
                this.addOptionRow(cloudSlider("卷云密度", 0, 3, 0.05,
                                pendingCirrusDensity, "%.2f 倍", value -> pendingCirrusDensity = (float) value));
                this.group("形态与光照");
                this.addOptionRow(cloudSlider("云片尺度", 0.25, 4, 0.05,
                                pendingCirrusScale, "%.2f 倍", value -> pendingCirrusScale = (float) value));
                this.addOptionRow(cloudSlider("沿风拉伸", 0.25, 3, 0.05,
                                pendingCirrusStretch, "%.2f 倍", value -> pendingCirrusStretch = (float) value));
                this.addOptionRow(cloudSlider("飘移速度", 0, 3, 0.05,
                                pendingCirrusSpeed, "%.2f 倍", value -> pendingCirrusSpeed = (float) value));
                this.addOptionRow(cloudSlider("卷云亮度", 0, 2, 0.05,
                                pendingCirrusBrightness, "%.2f 倍", value -> pendingCirrusBrightness = (float) value));
        }

        private Button cloudStyleButton(String label, Runnable edit) {
                // Ordinary buttons do not pass through the CycleButton staging hook.
                return Button.builder(Component.literal(label), button -> {
                        var before = captureTrackedFields();
                        edit.run();
                        recordButtonFieldDiff(before);
                        updateConfirmButtonState();
                        scheduleRebuild();
                }).width(150).build();
        }

        private void addCloudLayout(String label, float largeKm, int largeCount, float smallKm, int smallCount) {
                this.addOptionRow(cloudStyleButton(label, () -> {
                        // Save the user's manual distribution once across successive comparisons.
                        if (beforeCloudLayout == null) beforeCloudLayout = pendingYunjing.clone();
                        pendingYunjing[1] = largeKm;
                        pendingYunjing[2] = smallKm;
                        pendingYunjing[3] = largeCount;
                        pendingYunjing[4] = smallCount;
                }));
        }

        // The deployment tool publishes the version with the shader resources.
        // Cache once per client so a disk update doesn't relabel a running pipeline.
        private static final String YUNJING_MODEL_LABEL = yunjingModelLabel();

        private static String yunjingModelLabel() {
                try (var input = RTXSettingsScreen.class.getResourceAsStream("/shaders/cloud-version.txt")) {
                        if (input != null) {
                                String version = new String(input.readAllBytes(), java.nio.charset.StandardCharsets.US_ASCII).trim();
                                if (version.matches("19|20|21|22|23[B-C]|24|31")) return "云境 V" + version;
                        }
                } catch (java.io.IOException ignored) {
                        // Older resource packs may omit the version marker.
                }
                return "云境";
        }

        private void addYunjingOptions() {
                this.group("体积云模型");
                this.addOptionRow(CycleButton.builder(
                                on -> Component.literal(on ? YUNJING_MODEL_LABEL : "原版动态云"), pendingYunjing[0] != 0)
                                .withValues(false, true)
                                .create(Component.literal("模型"), (button, on) -> {
                                        if (!on) lastYunjing = pendingYunjing;
                                        pendingYunjing = on ? lastYunjing : RTXSettingsConfig.yunjingPreset(0);
                                        if (on) pendingCloudEnabled = true;
                                        scheduleRebuild();
                                }));
                if (pendingYunjing[0] == 0) return;
                this.group("选择云形会载入预设");
                String[] names = {"原版动态云", "晴天疏积云", "连片层积云", "成群高积云",
                                  "浓积云", "铁砧积雨云", "波状云街"};
                this.addOptionRow(CycleButton.builder(
                                mode -> Component.literal(names[mode]), (int) pendingYunjing[0])
                                .withValues(1, 2, 3, 4, 5, 6)
                                .create(Component.literal("云形"), (button, mode) -> {
                                        pendingYunjing = RTXSettingsConfig.yunjingPreset(mode);
                                        beforeCloudLayout = null;
                                        pendingCloudEnabled = true;
                                        scheduleRebuild();
                                }));
                this.group("快速分布 · 只改直径和数量");
                addCloudLayout("大云疏布", 7.6f, 12, 1.1f, 0);
                addCloudLayout("小云密布", 3.2f, 0, 1.15f, 1850);
                addCloudLayout("大云间点缀小云", 6.4f, 30, 1.25f, 245);
                addCloudLayout("连片云海", 6.9f, 235, 1.50f, 380);
                Button undoLayout = cloudStyleButton("还原切换前的分布", () -> {
                        if (beforeCloudLayout == null) return;
                        System.arraycopy(beforeCloudLayout, 1, pendingYunjing, 1, 4);
                        beforeCloudLayout = null;
                });
                undoLayout.active = beforeCloudLayout != null;
                this.addOptionRow(undoLayout);
                this.group("云团大小与疏密");
                this.addOptionRow(cloudSlider("大云直径", 1, 10, .05, pendingYunjing[1], "%.2f km", v -> pendingYunjing[1] = (float)v));
                this.addOptionRow(cloudSlider("大云数量", 0, 300, 1, pendingYunjing[3], "%.0f", v -> pendingYunjing[3] = (float)v));
                this.addOptionRow(cloudSlider("小云直径", .35, 3, .01, pendingYunjing[2], "%.2f km", v -> pendingYunjing[2] = (float)v));
                this.addOptionRow(cloudSlider("小云数量", 0, 2500, 1, pendingYunjing[4], "%.0f", v -> pendingYunjing[4] = (float)v));
                this.addOptionRow(cloudSlider("小云厚度上限", .2, 2, .01, pendingYunjing[6], "%.2f km", v -> pendingYunjing[6] = (float)v));
                this.addOptionRow(cloudSlider("云团连贯度", 0, 1, .01, pendingYunjing[5], "%.2f", v -> pendingYunjing[5] = (float)v));
                this.group("云境轮廓");
                this.addOptionRow(cloudSlider("云缘延展", 0, 1, .05, wispyReach, "%.2f", v -> wispyReach = (float)v));
                this.addOptionRow(cloudSlider("云顶饱满度", .05, 1, .05, wispyTopHeight, "%.2f", v -> wispyTopHeight = (float)v));
                this.addOptionRow(cloudStyleButton("恢复原始轮廓", () -> {
                        wispyReach = 1f;
                        wispyTopHeight = 1f;
                }));
                this.group("云量与密度");
        }

        private void addCloudOptions() {
                this.section = PAGE_CLOUD;
                this.addOptionRow(CycleButton.builder(
                                mode -> Component.literal(mode == 1 ? "虚幻动态天空" : "原版默认"),
                                this.pendingDynamicSkyCloudMode)
                                .withValues(0, 1)
                                .create(Component.literal("大气与云体系"),
                                                (button, mode) -> {
                                                        this.pendingDynamicSkyCloudMode = mode;
                                                        this.scheduleRebuild();
                                                }));
                this.addPageLink(PAGE_ADV_CLOUD);
                this.addPageLink(PAGE_CIRRUS);
                if (this.page == PAGE_CIRRUS) {
                        this.addCirrusOptions();
                        return;
                }
                if (this.pendingDynamicSkyCloudMode == 1) {

                        this.addSkySelector();
                        this.addOptionRow(CycleButton.builder(
                                        enabled -> Component.literal(enabled ? "开" : "关"),
                                        this.pendingCloudEnabled)
                                        .withValues(false, true)
                                        .create(Component.literal("体积云"),
                                                        (button, enabled) -> this.pendingCloudEnabled = enabled));
                        this.addYunjingOptions();
                        this.addOptionRow(cloudSlider("云量", 0.05, 0.85, 0.01,
                                        pendingCloudCoverage, "%.2f", value -> pendingCloudCoverage = (float) value));
                        this.addOptionRow(cloudSlider("云层密度", 0.10, 12.00, 0.05,
                                        pendingCloudDensity, "%.2f", value -> pendingCloudDensity = (float) value));
                        this.group("云层密度");
                        this.addOptionRow(CycleButton.builder(
                                        enabled -> Component.literal(enabled ? "开" : "关"),
                                        this.pendingCloudDensityRandomEnabled)
                                        .withValues(false, true)
                                        .create(Component.literal("每朵云密度随机"),
                                                        (button, enabled) -> {
                                                                this.pendingCloudDensityRandomEnabled = enabled;
                                                                this.scheduleRebuild();
                                                        }));
                        if (this.pendingCloudDensityRandomEnabled) {
                                this.addOptionRow(cloudSlider("随机密度下限（上限 5.00）", 0.10, 5.00, 0.05,
                                                pendingCloudDensityRandomMin, "%.2f",
                                                value -> pendingCloudDensityRandomMin = (float) value));
                        }
                        final float sizeRef = 0.55f;
                        final float sizeSlider = sizeRef / Math.max(pendingCloudSize, 0.05f);
                        this.group("形态与细节");
                        this.addOptionRow(cloudSlider("云团成型尺度", 0.45, 4.00, 0.05, sizeSlider, "%.2f 倍",
                                        value -> pendingCloudSize = sizeRef / (float) value));
                        this.addOptionRow(cloudSlider("宏观天气尺度", 0.25, 0.95, 0.05,
                                        pendingCloudWeatherScale, "%.2f",
                                        value -> pendingCloudWeatherScale = (float) value));
                        this.addOptionRow(cloudSlider("天气大尺度对比", 0.00, 1.50, 0.05,
                                        pendingCloudClusterBreakup, "%.2f",
                                        value -> pendingCloudClusterBreakup = (float) value));
                        this.addOptionRow(cloudSlider("三维侵蚀强度", 0.20, 1.50, 0.05,
                                        pendingCloudErosionScale, "%.2f",
                                        value -> pendingCloudErosionScale = (float) value));
                        this.addOptionRow(cloudSlider("三维侵蚀锐度", 0.50, 2.00, 0.05,
                                        shapeProfileCurve, "%.2f", value -> shapeProfileCurve = (float) value));
                        this.addOptionRow(cloudSlider("三维胞体细节尺度", 0.55, 2.00, 0.05,
                                        shapeDetailScale, "%.2f", value -> shapeDetailScale = (float) value));
                        this.addOptionRow(cloudSlider("高频细节强度", 0.50, 1.75, 0.05,
                                        shapeDetailContrast, "%.2f", value -> shapeDetailContrast = (float) value));
                        this.addOptionRow(cloudSlider("消光边缘锐度", 0.40, 1.50, 0.05,
                                        pendingCloudSharpness, "%.2f", value -> pendingCloudSharpness = (float) value));
                        this.addOptionRow(cloudSlider("云底起伏高度", 0.00, 1.25, 0.05,
                                        pendingCloudBaseErosion, "%.2f",
                                        value -> pendingCloudBaseErosion = (float) value));
                        this.addOptionRow(cloudSlider("厚云底压暗", 0.00, 1.50, 0.05,
                                        pendingCloudAnvilStrength, "%.2f",
                                        value -> pendingCloudAnvilStrength = (float) value));
                        this.addOptionRow(cloudSlider("高空风切倾斜", 0.00, 1.80, 0.05,
                                        shapeBottomSmoothPow, "%.2f", value -> shapeBottomSmoothPow = (float) value));
                        this.group("高度与厚度");
                        this.addOptionRow(cloudSlider("云底高度", 100.0, 8000.0, 50.0,
                                        pendingCloudBottom, "%.0f", value -> pendingCloudBottom = (float) value));
                        if (pendingYunjing[0] != 0)
                                this.addOptionRow(cloudSlider("云境云层厚度", 300, 12000, 10,
                                                pendingYunjing[7], "%.0f 米", v -> pendingYunjing[7] = (float)v));
                        else this.addOptionRow(cloudSlider("云层厚度", 300.0, 12000.0, 50.0,
                                        pendingCloudThickness, "%.0f", value -> pendingCloudThickness = (float) value));
                        this.addOptionRow(cloudSlider("云层球面曲率", 1.00, 10.00, 0.25,
                                        pendingCloudCurvature, "%.2f 倍", value -> pendingCloudCurvature = (float) value));

                        this.group("散射与光照");
                        this.addOptionRow(cloudSlider("多散射亮度贡献", 0.20, 1.50, 0.05,
                                        pendingCloudFarStepDensity, "%.2f",
                                        value -> pendingCloudFarStepDensity = (float) value));
                        this.addOptionRow(cloudSlider("多散射内部遮蔽", 0.20, 1.50, 0.05,
                                        pendingCloudWaveDeckStrength, "%.2f",
                                        value -> pendingCloudWaveDeckStrength = (float) value));
                        this.addOptionRow(cloudSlider("前向散射相函数", 0.05, 0.90, 0.05,
                                        pendingCloudType, "%.2f", value -> pendingCloudType = (float) value));
                        this.addOptionRow(new AbstractSliderButton(0, 0, 310, 20, Component.empty(),
                                        Math.min(Math.max((pendingCloudPowderEffect - 0.20f) / 1.60f, 0.0f), 1.0f)) {
                                {
                                        this.updateMessage();
                                }

                                @Override
                                protected void updateMessage() {
                                        double g2 = Math.round((this.value * 1.60 - 0.80) * 20.0) / 20.0;
                                        this.setMessage(Component.literal(String.format(
                                                        java.util.Locale.ROOT, "后向散射相函数: %.2f", g2)));
                                }

                                @Override
                                protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double g2 = Math.round((this.value * 1.60 - 0.80) * 20.0) / 20.0;
                                this.value = (g2 + 0.80) / 1.60;
                                RTXSettingsScreen.this.pendingCloudPowderEffect = (float) (g2 + 1.0);
                                this.updateMessage();
                                });
                        }
                        });
                        this.addOptionRow(cloudSlider("前后相函数混合", 0.00, 1.00, 0.05,
                                        pendingCloudSilver, "%.2f",
                                        value -> pendingCloudSilver = (float) value));
                        this.addOptionRow(cloudSlider("散射偏心率衰减", 0.05, 1.50, 0.05,
                                        pendingCloudSilverSpread, "%.2f",
                                        value -> pendingCloudSilverSpread = (float) value));
                        this.addOptionRow(cloudSliderWithZero("逆光银边强度", 0.00, 2.00, 0.05,
                                        pendingCloudBacklitSilverLining, "%.2f", "关",
                                        value -> pendingCloudBacklitSilverLining = (float) value));
                        this.addOptionRow(cloudSlider("云直射太阳光强度", 0.40, 1.80, 0.05,
                                        pendingCloudSunlightStrength, "%.2f",
                                        value -> pendingCloudSunlightStrength = (float) value));
                        this.addOptionRow(cloudSlider("云环境天光强度", 0.40, 1.60, 0.05,
                                        pendingPowderStrength, "%.2f",
                                        value -> pendingPowderStrength = (float) value));
                        this.group("天气联动");
                        this.addOptionRow(cloudSlider("天气系统联动", 0.00, 1.50, 0.05,
                                        pendingCloudWeatherCoupling, "%.2f",
                                        value -> pendingCloudWeatherCoupling = (float) value));
                        this.addOptionRow(cloudSlider("大气透视融入", 0.00, 1.50, 0.05,
                                        pendingCloudAerialStrength, "%.2f",
                                        value -> pendingCloudAerialStrength = (float) value));
                        this.addOptionRow(cloudSlider("云隙光柱强度", 0.00, 1.50, 0.05,
                                        pendingCloudCrepuscularStrength, "%.2f",
                                        value -> pendingCloudCrepuscularStrength = (float) value));
                        this.addOptionRow(cloudSlider("云底雨幡强度", 0.00, 1.50, 0.05,
                                        pendingCloudVirgaStrength, "%.2f",
                                        value -> pendingCloudVirgaStrength = (float) value));
                        this.addOptionRow(cloudSlider("夜间月光云亮度", 0.00, 2.00, 0.05,
                                        moonStrength, "%.2f",
                                        value -> moonStrength = (float) value));

                        this.group("性能与清晰度");
                        this.addOptionRow(CycleButton.builder(
                                        mode -> Component.literal(switch (mode) {
                                                case 0 -> "全像素（原生）";
                                                case 1 -> "二分之一棋盘（均衡）";
                                                default -> "四分之一四帧（最快）";
                                        }),
                                        this.pendingCloudTemporalMode)
                                        .withValues(1, 2, 0)
                                        .create(Component.literal("云分帧重建"),
                                                        (button, mode) -> this.pendingCloudTemporalMode = mode));
                        this.addOptionRow(cloudSlider("云渲染清晰度（远景）", 0, 100, 5,
                                        pendingCloudResFloorPercent, "%.0f%%（0=自动50%%）",
                                        value -> pendingCloudResFloorPercent = (int) Math.round(value)));
                        this.addOptionRow(cloudSliderWithZero("体积云神经超分", 0.00, 1.25, 0.05,
                                        pendingCloudNeuralSrStrength, "%.2f", "关（双三次）",
                                        value -> pendingCloudNeuralSrStrength = (float) value));
                        if (pendingYunjing[0] != 0)
                                this.addOptionRow(cloudSliderWithZero("云境远云脱离 RR", 0, 20000, 250,
                                                pendingYunjingBand, "%.0f 格", "全部进 RR",
                                                value -> pendingYunjingBand = (float)value));
                        else this.addOptionRow(cloudSliderWithZero("远云脱离降噪距离", 0, 20000, 250,
                                        pendingCloudFarBandSplitDistance, "%.0f 格", "全部进入降噪",
                                        value -> pendingCloudFarBandSplitDistance = (float) value));

                        if (this.page == PAGE_ADV_CLOUD) {
                                this.section = this.page;

                                this.group("动态与细节");
                                this.addOptionRow(cloudSlider("高频扭曲扰动", 0.00, 1.50, 0.05,
                                                pendingCloudTurbulenceBoil, "%.2f",
                                                value -> pendingCloudTurbulenceBoil = (float) value));
                                this.addOptionRow(cloudSlider("雷暴云内闪电", 0.00, 2.00, 0.05,
                                                pendingCloudLightningStrength, "%.2f",
                                                value -> pendingCloudLightningStrength = (float) value));
                                this.addOptionRow(cloudSlider("云距上限", 12000.0, 60000.0, 2000.0,
                                                pendingCloudViewDistance, "%.0f 格",
                                                value -> pendingCloudViewDistance = (float) value));
                                this.addOptionRow(cloudSlider("云飘移速度倍率", 0.00, 2.00, 0.05,
                                                pendingCloudDriftSpeedMul, "%.2f",
                                                value -> pendingCloudDriftSpeedMul = (float) value));
                                this.addOptionRow(cloudSlider("云翻涌演化速度", 0.00, 2.00, 0.05,
                                                pendingCloudConvectionSpeed, "%.2f",
                                                value -> pendingCloudConvectionSpeed = (float) value));

                                this.section = PAGE_CLOUD;
                        }
                } else {

                        this.addSkySelector();
                        this.addOptionRow(CycleButton.builder(
                                        mode -> Component.literal(switch (mode) {
                                                case 1 -> "积雨云砧 + 乳状底";
                                                case 2 -> "波浪层积云 / 云街";
                                                case 4 -> "三形态同天共存";
                                                case 5 -> "日落火烧云 (疏积云)";
                                                default -> "自然积云 (经典)";
                                        }),
                                        this.pendingCloudMorphMode)
                                        .withValues(0, 1, 2, 4, 5)
                                        .create(Component.literal("云形态模式"),
                                                        (button, mode) -> this.pendingCloudMorphMode = mode));
                        this.addOptionRow(CycleButton.builder(
                                        enabled -> Component.literal(enabled ? "开" : "关"),
                                        this.pendingCloudEnabled)
                                        .withValues(false, true)
                                        .create(Component.literal("体积云"),
                                                        (button, enabled) -> this.pendingCloudEnabled = enabled));
                        this.addOptionRow(cloudSlider("云量", 0.15, 0.85, 0.01,
                                        pendingCloudCoverage, "%.2f", value -> pendingCloudCoverage = (float) value));
                        this.group("形态与细节");
                        this.addOptionRow(cloudSlider("天气尺度 / 云团间距", 0.25, 0.95, 0.05,
                                        pendingCloudWeatherScale, "%.2f", value -> pendingCloudWeatherScale = (float) value));
                        this.addOptionRow(cloudSlider("云团疏密 / 聚合度", 0.00, 1.20, 0.05,
                                        pendingCloudClusterBreakup, "%.2f",
                                        value -> pendingCloudClusterBreakup = (float) value));
                        this.addOptionRow(cloudSlider("云型倾向 (层云↔塔状积云)", 0.00, 1.00, 0.05,
                                        pendingCloudType, "%.2f", value -> pendingCloudType = (float) value));
                        this.addOptionRow(cloudSlider("云顶塔状 / 立体隆起", 0.55, 1.85, 0.05,
                                        shapeProfileCurve, "%.2f", value -> shapeProfileCurve = (float) value));
                        this.addOptionRow(cloudSlider("菜花鼓包立体度", 0.50, 1.75, 0.05,
                                        shapeDetailContrast, "%.2f", value -> shapeDetailContrast = (float) value));
                        this.addOptionRow(cloudSlider("细节纹理缩放 (粗大↔细腻)", 0.55, 2.00, 0.05,
                                        shapeDetailScale, "%.2f", value -> shapeDetailScale = (float) value));
                        this.addOptionRow(cloudSlider("边缘锐利度 (柔雾↔雕塑边)", 0.40, 1.50, 0.05,
                                        pendingCloudSharpness, "%.2f", value -> pendingCloudSharpness = (float) value));
                        this.addOptionRow(cloudSlider("云底起伏 / 底部雕蚀", 0.00, 1.25, 0.05,
                                        pendingCloudBaseErosion, "%.2f", value -> pendingCloudBaseErosion = (float) value));
                        this.addOptionRow(cloudSlider("云底平底过渡厚度", 0.14, 0.45, 0.01,
                                        shapeBottomSmoothHeight, "%.2f", value -> shapeBottomSmoothHeight = (float) value));
                        this.addOptionRow(cloudSlider("高空风切倾斜度", 0.00, 1.80, 0.05,
                                        shapeBottomSmoothPow, "%.2f", value -> shapeBottomSmoothPow = (float) value));
                        this.group("特殊云型");
                        this.addOptionRow(cloudSlider("积雨云砧顶 / 乳状底", 0.00, 1.50, 0.05,
                                        pendingCloudAnvilStrength, "%.2f", value -> pendingCloudAnvilStrength = (float) value));
                        this.addOptionRow(cloudSlider("层积波浪", 0.00, 1.50, 0.05,
                                        pendingCloudWaveDeckStrength, "%.2f",
                                        value -> pendingCloudWaveDeckStrength = (float) value));
                        this.addOptionRow(cloudSlider("地形抬升 / 山帽云强度", 0.00, 1.50, 0.05,
                                        pendingCloudOrographicStrength, "%.2f",
                                        value -> pendingCloudOrographicStrength = (float) value));
                        this.group("高度与厚度");
                        this.addOptionRow(cloudSlider("云底高度", 400.0, 2800.0, 50.0,
                                        pendingCloudBottom, "%.0f", value -> pendingCloudBottom = (float) value));
                        this.addOptionRow(cloudSlider("云层厚度", 800.0, 3600.0, 50.0,
                                        pendingCloudThickness, "%.0f", value -> pendingCloudThickness = (float) value));
                        this.addOptionRow(cloudSlider("云层球面曲率", 1.00, 10.00, 0.25,
                                        pendingCloudCurvature, "%.2f 倍", value -> pendingCloudCurvature = (float) value));
                        this.group("云层密度");
                        this.addOptionRow(cloudSlider("云体密度", 0.80, 3.50, 0.05,
                                        pendingCloudDensity, "%.2f", value -> pendingCloudDensity = (float) value));
                        this.addOptionRow(CycleButton.builder(
                                        enabled -> Component.literal(enabled ? "开" : "关"),
                                        this.pendingCloudDensityRandomEnabled)
                                        .withValues(false, true)
                                        .create(Component.literal("每朵云密度随机"),
                                                        (button, enabled) -> {
                                                                this.pendingCloudDensityRandomEnabled = enabled;
                                                                this.scheduleRebuild();
                                                        }));
                        if (this.pendingCloudDensityRandomEnabled) {
                                this.addOptionRow(cloudSlider("随机密度下限（上限 5.00）", 0.10, 5.00, 0.05,
                                                pendingCloudDensityRandomMin, "%.2f",
                                                value -> pendingCloudDensityRandomMin = (float) value));
                        }
                        final float sizeRef = 0.55f;
                        final float sizeSlider = sizeRef / Math.max(pendingCloudSize, 0.05f);
                        this.group("");
                        this.addOptionRow(cloudSlider("云的大小", 0.45, 2.00, 0.05, sizeSlider, "%.2f 倍",
                                        value -> pendingCloudSize = sizeRef / (float) value));
                        this.group("性能与清晰度");
                        this.addOptionRow(cloudSlider("云渲染清晰度 (RR 远带)", 0, 100, 5,
                                        pendingCloudResFloorPercent, "%.0f%% (0=自动50%%)",
                                        value -> pendingCloudResFloorPercent = (int) Math.round(value)));
                        this.addOptionRow(cloudSliderWithZero("体积云神经超分 (NCSR)", 0.00, 1.25, 0.05,
                                        pendingCloudNeuralSrStrength, "%.2f", "关 (双三次)",
                                        value -> pendingCloudNeuralSrStrength = (float) value));
                        this.addOptionRow(cloudSliderWithZero("远云脱离 RR 距离", 0, 20000, 250,
                                        pendingCloudFarBandSplitDistance, "%.0f 格", "全部进RR",
                                        value -> pendingCloudFarBandSplitDistance = (float) value));
                        this.addOptionRow(CycleButton.builder(
                                        mode -> Component.literal(switch (mode) {
                                                case 0 -> "全像素 (原生)";
                                                case 1 -> "1/2 棋盘 (均衡)";
                                                default -> "1/4 四帧 (最快)";
                                        }),
                                        this.pendingCloudTemporalMode)
                                        .withValues(1, 2, 0)
                                        .create(Component.literal("云分帧重建"),
                                                        (button, mode) -> this.pendingCloudTemporalMode = mode));
                        this.addOptionRow(cloudSlider("大气透视融入", 0.00, 1.50, 0.05,
                                        pendingCloudAerialStrength, "%.2f",
                                        value -> pendingCloudAerialStrength = (float) value));

                        this.group("天气联动");
                        this.addOptionRow(cloudSlider("天气系统联动", 0.00, 1.50, 0.05,
                                        pendingCloudWeatherCoupling, "%.2f",
                                        value -> pendingCloudWeatherCoupling = (float) value));
                        this.addOptionRow(cloudSlider("云底阴影 / 雷暴暗度", 0.00, 1.50, 0.05,
                                        pendingCloudStormDarkness, "%.2f",
                                        value -> pendingCloudStormDarkness = (float) value));
                        this.addOptionRow(new AbstractSliderButton(0, 0, 310, 20, Component.empty(),
                                        Math.min(Math.max(pendingCloudSilverSpread, 0.0f), 1.5f) / 1.5) {
                                {
                                        this.updateMessage();
                                }

                                @Override
                                protected void updateMessage() {
                                        double s = Math.round(this.value * 30.0) / 20.0;
                                        this.setMessage(Component.literal(String.format(
                                                        java.util.Locale.ROOT, "逆光银边（幅+宽联动）: %.2f", s)));
                                }

                                @Override
                                protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double s = Math.round(this.value * 30.0) / 20.0;
                                this.value = s / 1.5;
                                RTXSettingsScreen.this.pendingCloudSilverSpread = (float) s;
                                RTXSettingsScreen.this.pendingCloudSilver = (float) Math.min(Math.max(0.5 * s, 0.0),
                                1.0);
                                this.updateMessage();
                                });
                        }
                        });
                        this.group("散射与光照");
                        this.addOptionRow(cloudSliderWithZero("逆光银边强度", 0.00, 2.00, 0.05,
                                        pendingCloudBacklitSilverLining, "%.2f", "关",
                                        value -> pendingCloudBacklitSilverLining = (float) value));
                        this.addOptionRow(cloudSlider("受光立体对比 (Powder)", 0.00, 1.20, 0.05,
                                        pendingCloudPowderEffect, "%.2f",
                                        value -> pendingCloudPowderEffect = (float) value));
                        this.addOptionRow(cloudSlider("晚霞暖色增强", 0.00, 1.60, 0.05,
                                        pendingCloudSunsetWarmth, "%.2f",
                                        value -> pendingCloudSunsetWarmth = (float) value));
                        this.addOptionRow(cloudSlider("云直射太阳光强度", 0.40, 1.80, 0.05,
                                        pendingCloudSunlightStrength, "%.2f",
                                        value -> pendingCloudSunlightStrength = (float) value));
                        this.addOptionRow(cloudSlider("云环境天光强度", 0.40, 1.60, 0.05,
                                        pendingPowderStrength, "%.2f",
                                        value -> pendingPowderStrength = (float) value));
                        this.addOptionRow(cloudSlider("夜间月光云亮度", 0.00, 2.00, 0.05,
                                        moonStrength, "%.2f",
                                        value -> moonStrength = (float) value));
                        this.addOptionRow(cloudSlider("高空火烧云顶底色差", 0.00, 1.50, 0.05,
                                        pendingCloudAlpenglowContrast, "%.2f",
                                        value -> pendingCloudAlpenglowContrast = (float) value));
                        this.addOptionRow(cloudSlider("云底雨幡强度", 0.00, 1.50, 0.05,
                                        pendingCloudVirgaStrength, "%.2f",
                                        value -> pendingCloudVirgaStrength = (float) value));
                        this.addOptionRow(cloudSlider("Mie 光学彩云 / 日华 / 宝光", 0.00, 1.50, 0.05,
                                        pendingCloudMieOpticsStrength, "%.2f",
                                        value -> pendingCloudMieOpticsStrength = (float) value));
                        this.addOptionRow(cloudSlider("高空云缝耶稣光 (千米级)", 0.00, 1.50, 0.05,
                                        pendingCloudCrepuscularStrength, "%.2f",
                                        value -> pendingCloudCrepuscularStrength = (float) value));

                        if (this.page == PAGE_ADV_CLOUD) {
                                this.section = this.page;

                                this.group("动态与细节");
                                this.addOptionRow(cloudSlider("云缘细节侵蚀", 0.20, 1.50, 0.05,
                                                pendingCloudErosionScale, "%.2f",
                                                value -> pendingCloudErosionScale = (float) value));
                                this.addOptionRow(cloudSlider("云缘卷曲 / 羽化", 0.00, 1.50, 0.05,
                                                wispyStrength, "%.2f",
                                                value -> wispyStrength = (float) value));
                                this.addOptionRow(cloudSlider("对流沸腾与去重复强度", 0.00, 1.50, 0.05,
                                                pendingCloudTurbulenceBoil, "%.2f",
                                                value -> pendingCloudTurbulenceBoil = (float) value));
                                this.addOptionRow(cloudSlider("3D 多重散射亮度", 0.20, 1.50, 0.05,
                                                pendingCloudFarStepDensity, "%.2f",
                                                value -> pendingCloudFarStepDensity = (float) value));
                                this.addOptionRow(cloudSlider("SH1 方向多散射立体度", 0.00, 1.50, 0.05,
                                                pendingCloudSh1Strength, "%.2f",
                                                value -> pendingCloudSh1Strength = (float) value));
                                this.addOptionRow(cloudSlider("在线神经自适应", 0.00, 1.00, 0.05,
                                                pendingCloudOnlineResidual, "%.2f",
                                                value -> pendingCloudOnlineResidual = (float) value));
                                this.addOptionRow(cloudSlider("雷暴云内闪电", 0.00, 2.00, 0.05,
                                                pendingCloudLightningStrength, "%.2f",
                                                value -> pendingCloudLightningStrength = (float) value));
                                this.addOptionRow(cloudSlider("云距上限", 12000.0, 60000.0, 2000.0,
                                                pendingCloudViewDistance, "%.0f 格",
                                                value -> pendingCloudViewDistance = (float) value));
                                this.addOptionRow(cloudSlider("云飘移速度倍率", 0.00, 2.00, 0.05,
                                                pendingCloudDriftSpeedMul, "%.2f",
                                                value -> pendingCloudDriftSpeedMul = (float) value));
                                this.addOptionRow(cloudSlider("云翻涌演化速度", 0.00, 2.00, 0.05,
                                                pendingCloudConvectionSpeed, "%.2f",
                                                value -> pendingCloudConvectionSpeed = (float) value));

                                this.section = PAGE_CLOUD;
                        }
                }

                // 2026-11-11：云隙光（云缝里漏下来的太阳光柱）。三根滑条对应
                // cloudParams4.y/.z/.w —— 强度=云层光学厚度倍率，缝宽=洞的大小。
                // 2026-11-21 精简批：归入「体积云」页主界面（顾问 §4.1）。
                this.section = PAGE_CLOUD;
                this.group("云隙光");
                this.addOptionRow(CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                this.pendingCloudGapEnabled)
                                .withValues(false, true)
                                .create(Component.literal("云隙光（云缝漏光）"),
                                                (button, enabled) -> this.pendingCloudGapEnabled = enabled));
                this.addOptionRow(cloudSlider("云隙光强度", 0.0, 4.0, 0.05,
                                pendingCloudGapStrength, "%.2f",
                                value -> pendingCloudGapStrength = (float) value));
                this.addOptionRow(cloudSlider("云隙缝宽", 0.0, 1.0, 0.05,
                                pendingCloudGapWidth, "%.2f",
                                value -> pendingCloudGapWidth = (float) value));
        }

        private void loadCirrusSettings() {
                var cirrus = RTXSettingsConfig.getCirrusSettings();
                this.pendingCirrusEnabled = cirrus.enabled();
                this.pendingCirrusAltitude = cirrus.altitude();
                this.pendingCirrusCoverageBias = cirrus.coverageBias();
                this.pendingCirrusDensity = cirrus.density();
                this.pendingCirrusScale = cirrus.scale();
                this.pendingCirrusStretch = cirrus.stretch();
                this.pendingCirrusSpeed = cirrus.speed();
                this.pendingCirrusBrightness = cirrus.brightness();
        }

        private void addSkySelector() {
                String[] names = new String[SkyPreset.count() + 1];
                String active = ClientWeather.activeName();
                names[0] = active.isEmpty() || pendingSkyWeatherPreset != 0
                                ? "自动随机" : "自动随机 · " + active;
                for (int id = 1; id < names.length; id++) names[id] = SkyPreset.get(id).name();
                this.addOptionRow(this.presetCycle("天气预设", names, this::selectSky, pendingSkyWeatherPreset));
        }

        private void selectSky(int mode) {
                // 天气预设同属按钮切换类：只暂存选择，底部「确认」后再切换天气并下发。
                this.pendingSkyWeatherPreset = mode;
                this.scheduleRebuild();
        }

        private void applySelectedSkyPresetNow() {
                ClientWeather.select(this.pendingSkyWeatherPreset);
                this.loadCloudSettings(RTXSettingsConfig.getCloudSettings());
                this.loadCirrusSettings();
                this.loadCloudShape2Settings(RTXSettingsConfig.getCloudShape2Settings());
                this.loadCloudLight2Settings(RTXSettingsConfig.getCloudLight2Settings());
                this.loadCloudDetailSettings(RTXSettingsConfig.getCloudDetailSettings());
                this.loadCloudWeatherStyleSettings(RTXSettingsConfig.getCloudWeatherStyleSettings());
                this.loadCloudAerialSettings(RTXSettingsConfig.getCloudAerialSettings());
                var gap = RTXSettingsConfig.getCloudGapSettings();
                pendingCloudGapEnabled = gap.enabled();
                pendingCloudGapStrength = gap.strength();
                pendingCloudGapWidth = gap.width();
                pendingCloudDensityRandomEnabled = RTXSettingsConfig.isCloudDensityRandomEnabled();
                pendingCloudDensityRandomMin = RTXSettingsConfig.getCloudDensityRandomMin();
                pendingCloudMorphMode = RTXSettingsConfig.getCloudMorphMode();
                pendingCloudAnvilStrength = RTXSettingsConfig.getCloudAnvilStrength();
                pendingCloudWaveDeckStrength = RTXSettingsConfig.getCloudWaveDeckStrength();
                pendingCloudType = RTXSettingsConfig.getCloudType();
                pendingCloudSilver = RTXSettingsConfig.getCloudSilver();
                pendingCloudErosionScale = RTXSettingsConfig.getCloudErosionScale();
                pendingCloudWeatherScale = RTXSettingsConfig.getCloudWeatherScale();
                pendingCloudViewDistance = RTXSettingsConfig.getCloudViewDistance();
                pendingCloudClusterBreakup = RTXSettingsConfig.getCloudClusterBreakup();
                pendingCloudCurvature = RTXSettingsConfig.getCloudCurvature();
        }

        private void addWeatherOptions() {
                this.section = PAGE_FOG;

                this.addSkySelector();
                this.addOptionRow(cloudSlider("自动随机间隔", 1, 60, 1,
                                pendingSkyWeatherMinutes, "%.0f 分钟", value -> {
                                        pendingSkyWeatherMinutes = (int) Math.round(value);
                                        RTXSettingsConfig.setSkyWeatherMinutes(pendingSkyWeatherMinutes);
                                }));
                this.addOptionRow(cloudSlider("天气过渡时长", 1.0, 60.0, 1.0,
                                pendingUdwTransitionSeconds, "%.0f 秒",
                                value -> {
                                        this.pendingUdwTransitionSeconds = (float) value;
                                        RTXSettingsConfig.setUdwTransitionSeconds(this.pendingUdwTransitionSeconds);
                                }));

                // 2026-11-21 精简批（顾问 §4.1 页 4「雾与天气」）：原「体积雾与体积光」
                // +「降雨」两页合并；主界面留高频项，其余进「高级选项」折叠。
                this.addOptionRow(this.presetCycle("雾氛围",
                                new String[] { "现役 · 电影晨雾", "通透 · 高能见度", "浓密 · 林间薄雾", "剧场 · 强丁达尔" },
                                this::applyFogStylePreset, this.fogStyleIndex));

                this.group("雾与能见度");
                this.addOptionRow(CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                this.pendingFogEnabled)
                                .withValues(false, true)
                                .create(Component.literal("体积雾"),
                                                (button, enabled) -> this.pendingFogEnabled = enabled));
                this.addOptionRow(CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                this.pendingGodRayEnabled)
                                .withValues(false, true)
                                .create(Component.literal("体积光柱（介质散射）"),
                                                (button, enabled) -> this.pendingGodRayEnabled = enabled));
                this.addOptionRow(cloudSlider("雾密度基准", 0.00, 100.00, 0.50,
                                pendingFogDensity, "%.2f", value -> pendingFogDensity = (float) value));
                this.addOptionRow(cloudSlider("雾太阳前向散射", 0.00, 4.00, 0.05,
                                pendingFogSunStrength, "%.2f", value -> pendingFogSunStrength = (float) value));
                this.addOptionRow(cloudSlider("远景 LOD 雾能见度", 64, 1024, 32,
                                pendingFogMaxDistance, "%.0f 格", value -> pendingFogMaxDistance = (float) value));
                this.group("晨雾与雨雾");
                this.addOptionRow(cloudSlider("晨雾增强（峰值倍率）", 1.0, 3.0, 0.05,
                                pendingFogDawnBoost, "%.2f 倍", value -> pendingFogDawnBoost = (float) value));
                this.addOptionRow(cloudSlider("体积光柱强度（介质）", 0.0, 3.0, 0.05,
                                pendingGodRayIntensity, "%.2f", value -> pendingGodRayIntensity = (float) value));
                this.addOptionRow(cloudSlider("团雾强度（近场+远景LOD）", 0.0, 2.0, 0.05,
                                pendingFogShapeStrength, "%.2f",
                                value -> pendingFogShapeStrength = (float) value));
                this.addOptionRow(cloudSlider("雨天雨雾强度", 0.0, 8.0, 0.25,
                                pendingFogRainBoost, "%.2f 倍", value -> pendingFogRainBoost = (float) value));
                this.addOptionRow(cloudSlider("云雾联动强度", 0.0, 2.0, 0.05,
                                pendingCloudFogCoupling, "%.2f",
                                value -> pendingCloudFogCoupling = (float) value));
                this.addOptionRow(cloudSlider("神经体积雾多散射", 0.0, 1.5, 0.05,
                                pendingFogNeuralMsStrength, "%.2f",
                                value -> pendingFogNeuralMsStrength = (float) value));
                this.addPageLink(PAGE_ADV_FOG);

                if (this.page == PAGE_ADV_FOG) {
                        this.section = this.page;
                        this.group("雾层与散射");
                        this.addOptionRow(cloudSlider("雾层上界", -64, 320, 1,
                                        pendingFogHeight, "%.0f 格", value -> pendingFogHeight = (float) value));
                        this.addOptionRow(cloudSlider("雾层下界", -64, 320, 1,
                                        pendingFogScaleHeight, "%.0f 格",
                                        value -> pendingFogScaleHeight = (float) value));
                        this.addOptionRow(cloudSlider("环境散射强度", 0.00, 4.00, 0.05,
                                        pendingFogAmbientStrength, "%.2f",
                                        value -> pendingFogAmbientStrength = (float) value));
                        this.addOptionRow(cloudSlider("散射各向异性 g", 0.00, 0.90, 0.05,
                                        pendingFogAnisotropy, "%.2f", value -> pendingFogAnisotropy = (float) value));
                        this.addOptionRow(cloudSlider("近处留白距离", 0, 64, 2,
                                        pendingFogStartDistance, "%.0f 格",
                                        value -> pendingFogStartDistance = (float) value));

                        // 2026-12-04：原独立"平流雾"已合并入统一 3D 团雾与雨天雨雾，仅保留卷曲涡流与色偏。
                        this.addOptionRow(cloudSlider("团雾 / 雨雾卷曲涡流", 0.0, 2.0, 0.05,
                                        pendingFogCurlStrength, "%.2f",
                                        value -> pendingFogCurlStrength = (float) value));
                        this.group("雾色");
                        this.addOptionRow(cloudSlider("雾色偏红", 0.5, 1.5, 0.05,
                                        pendingFogTintR, "%.2f",
                                        value -> pendingFogTintR = (float) value));
                        this.addOptionRow(cloudSlider("雾色偏绿", 0.5, 1.5, 0.05,
                                        pendingFogTintG, "%.2f",
                                        value -> pendingFogTintG = (float) value));
                        this.addOptionRow(cloudSlider("雾色偏蓝", 0.5, 1.5, 0.05,
                                        pendingFogTintB, "%.2f",
                                        value -> pendingFogTintB = (float) value));

                        this.section = PAGE_FOG;
                }

                this.section = PAGE_FOG;

                this.group("雨痕与涟漪");
                this.addOptionRow(cloudSlider("侧面雨痕强度", 0.0, 6.0, 0.05,
                                pendingRainWallDripBump, "%.2f 倍",
                                value -> pendingRainWallDripBump = (float) value));
                this.addOptionRow(cloudSlider("地面水洼涟漪", 0.0, 6.0, 0.05,
                                pendingPuddleRippleStrength, "%.2f 倍",
                                value -> pendingPuddleRippleStrength = (float) value));
                this.addOptionRow(cloudSlider("水面雨波强度", 0.0, 3.0, 0.05,
                                pendingRainRippleStrength, "%.2f 倍",
                                value -> pendingRainRippleStrength = (float) value));

                this.addOptionRow(CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                this.pendingRainWallEnabled)
                                .withValues(false, true)
                                .create(Component.literal("墙面雨痕"),
                                                (button, enabled) -> this.pendingRainWallEnabled = enabled));

                if (this.page == PAGE_ADV_FOG) {
                        this.section = this.page;
                        this.group("雨丝与波纹");
                        this.addOptionRow(cloudSlider("雨波纹尺寸", 0.25, 4.0, 0.05,
                                        pendingRainRippleSize, "%.2f 倍",
                                        value -> pendingRainRippleSize = (float) value));
                        this.addOptionRow(cloudSlider("雨线粗细", 1.0, 40.0, 0.1,
                                        pendingRainWidth, "%.1f 毫米", value -> pendingRainWidth = (float) value));
                        this.addOptionRow(cloudSlider("雨线长度", 0.4, 8.0, 0.1,
                                        pendingRainStreakLength, "%.1f 格",
                                        value -> pendingRainStreakLength = (float) value));
                        this.addOptionRow(cloudSlider("雨线浓度", 0.05, 1.0, 0.01,
                                        pendingRainOpacity, "%.2f", value -> pendingRainOpacity = (float) value));
                        this.addOptionRow(cloudSlider("雨线数量（性能）", 0.1, 2.0, 0.05,
                                        pendingRainDensityScale, "%.2f 倍",
                                        value -> pendingRainDensityScale = (float) value));
                        this.addOptionRow(cloudSlider("雨线亮度", 0.05, 3.0, 0.01,
                                        pendingRainBrightness, "%.2f 倍",
                                        value -> pendingRainBrightness = (float) value));

                        this.group("降雪");
                        this.addOptionRow(cloudSlider("雪密度", 0.25, 4.0, 0.05,
                                        pendingSnowDensity, "%.2f 倍", value -> pendingSnowDensity = (float) value));
                        this.addOptionRow(cloudSlider("雪片大小", 0.25, 4.0, 0.05,
                                        pendingSnowSize, "%.2f 倍", value -> pendingSnowSize = (float) value));
                        this.addOptionRow(cloudSlider("雪浓度", 0.05, 1.0, 0.01,
                                        pendingSnowOpacity, "%.2f", value -> pendingSnowOpacity = (float) value));
                        this.addOptionRow(cloudSlider("雪亮度", 0.05, 3.0, 0.01,
                                        pendingSnowBrightness, "%.2f 倍",
                                        value -> pendingSnowBrightness = (float) value));
                        this.addOptionRow(cloudSlider("雪下落速度", 0.25, 4.0, 0.05,
                                        pendingSnowFallSpeed, "%.2f 倍", value -> pendingSnowFallSpeed = (float) value));
                        this.addOptionRow(cloudSlider("雪摇摆幅度", 0.0, 1.0, 0.05,
                                        pendingSnowSway, "%.2f 格", value -> pendingSnowSway = (float) value));

                        this.group("墙面雨痕");
                        this.addOptionRow(cloudSlider("墙面湿度", 0.0, 2.0, 0.05,
                                        pendingRainWallWetness, "%.2f 倍",
                                        value -> pendingRainWallWetness = (float) value));
                        this.addOptionRow(cloudSlider("墙面水滴密度", 0.0, 1.0, 0.01,
                                        pendingRainWallDripDensity, "%.2f",
                                        value -> pendingRainWallDripDensity = (float) value));
                        this.addOptionRow(cloudSlider("墙面水流速度", 0.1, 4.0, 0.05,
                                        pendingRainWallDripSpeed, "%.2f 倍",
                                        value -> pendingRainWallDripSpeed = (float) value));
                        this.addOptionRow(cloudSlider("墙面水滴大小", 0.25, 4.0, 0.05,
                                        pendingRainWallDripSize, "%.2f 倍",
                                        value -> pendingRainWallDripSize = (float) value));
                        this.addOptionRow(cloudSlider("墙面雨范围（性能）", 16, 160, 8,
                                        pendingRainWallDistance, "%.0f 格",
                                        value -> pendingRainWallDistance = (float) value));

                        this.section = PAGE_FOG;
                }
        }

        private void addWaterOptions() {
                this.section = PAGE_WATER;

                // 2026-11-21 精简批（顾问 §4.1 页 5「水面与材质」）：原「水面」+
                // 「材质与画面」两页合并；主界面留高频项，FFT/交互波/SSS 微调进「高级选项」。
                this.addOptionRow(CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"), waterFftEnabled)
                                .withValues(false, true).create(Component.literal("自然波浪"),
                                                (button, enabled) -> waterFftEnabled = enabled));
                this.addOptionRow(cloudSlider("主浪高度", 0.0, 2.0, 0.05,
                                pendingWaterStyleWaveScale, "%.2f", value -> pendingWaterStyleWaveScale = (float) value));
                this.addOptionRow(cloudSlider("浪峰间距", 0.4, 1.4, 0.05,
                                waterWaveSpacing, "%.2f 倍", value -> waterWaveSpacing = (float) value));
                this.addOptionRow(cloudSlider("风浪速度", 0.25, 1.6, 0.05,
                                waterFftWindSpeed * 0.5f, "%.2f 倍", value -> waterFftWindSpeed = (float) value * 2));
                this.addOptionRow(cloudSlider("泡沫强度", 0.0, 1.5, 0.05,
                                waterWaveFoam, "%.2f 倍", value -> waterWaveFoam = (float) value));
                this.addOptionRow(cloudSlider("浪尖水花", 0.0, 2.0, 0.05,
                                waterWaveSpray, "%.2f 倍", value -> waterWaveSpray = (float) value));
                this.addOptionRow(cloudSlider("青绿水色", 0.0, 1.0, 0.01,
                                pendingWaterStyleTintMix, "%.2f", value -> pendingWaterStyleTintMix = (float) value));
                this.addOptionRow(cloudSlider("水体浓度", 0.25, 4.0, 0.05,
                                pendingWaterStyleDensityScale, "%.2f 倍",
                                value -> pendingWaterStyleDensityScale = (float) value));
                // 2026-12-06 页面精简：「焦散亮度」「材质反射焦散」移入下方高级折叠的
                // 「材质 · 视差 · 光照」组（低频项，主界面只留水色 / 浓度 / 波浪 / 交互波）。
                this.addOptionRow(cloudSlider("交互波强度", 0.0, 2.0, 0.05,
                                waterWaveStrength, "%.2f 倍", value -> waterWaveStrength = (float) value));
                this.addPageLink(PAGE_ADV_WATER);
                this.addOptionRow(CycleButton.<Integer>builder(
                                mode -> Component.literal(mode == 2 ? "硬核模式" : (mode == 1 ? "标准" : "关")),
                                this.pendingMaterialReflectCausticStrength >= 1.5f ? 2
                                                : (this.pendingMaterialReflectCausticStrength > 0.01f ? 1 : 0))
                                .withValues(0, 1, 2)
                                .create(
                                                Component.literal("折射焦散"),
                                                (button, mode) -> this.pendingMaterialReflectCausticStrength =
                                                                (mode == 2) ? 2.0f : ((mode == 1) ? 1.0f : 0.0f)));

                if (this.page == PAGE_ADV_WATER) {
                        this.section = this.page;

                        this.group("透光与焦散");
                        this.addOptionRow(cloudSlider("波峰透光强度", 0, 2, 0.05,
                                        wpCrestBacklit, "%.2f", value -> wpCrestBacklit = (float) value));
                        this.addOptionRow(cloudSlider("焦散亮度", 0.0, 4.0, 0.05,
                                        pendingWaterStyleCausticStrength, "%.2f",
                                        value -> pendingWaterStyleCausticStrength = (float) value));
                        this.addOptionRow(cloudSlider("焦散色散", 0, 1, 0.01,
                                        wpCausticDispersion, "%.2f", value -> wpCausticDispersion = (float) value));
                        this.addOptionRow(cloudSlider("焦散水深弥散", 0, 1, 0.01,
                                        wpCausticDepthDiffusion, "%.2f",
                                        value -> wpCausticDepthDiffusion = (float) value));
                        this.addOptionRow(CycleButton.builder(
                                        enabled -> Component.literal(enabled ? "开" : "关"), wpPhysicalPhase)
                                        .withValues(false, true).create(Component.literal("水下物理相位"),
                                                        (button, value) -> wpPhysicalPhase = value));
                        // 2026-11-20 审计 ⑥：「反射焦散强度」已无生效消费者。它写的是
                        // waterWaveParams.w，唯一读取点是 rgen_glossy.glsl:1364-1372 的反射焦散增益，
                        // 而那条增益已按 RTX Remix 的水面模型整体关掉
                        // （WATER_REFLECT_CAUSTIC_ENABLED=false：Remix 的水面反射只吃场景辐亮度，
                        // 不采焦散图）。留个拨了没反应的滑条只会误导，入口移除，存档字段保留。

                        this.group("交互波");
                        this.addOptionRow(cloudSlider("交互波标定", 0.0, 1.0, 0.05,
                                        waterWaveCalibration, "%.2f", value -> waterWaveCalibration = (float) value));
                        this.addOptionRow(cloudSlider("交互波法线混合", 0.0, 1.0, 0.05,
                                        waterWaveBlend, "%.2f", value -> waterWaveBlend = (float) value));
                        this.addOptionRow(cloudSlider("波场海绵层", 0.0, 0.45, 0.01,
                                        waterSimSpongeWidth, "%.2f", value -> waterSimSpongeWidth = (float) value));
                        this.addOptionRow(CycleButton.builder(
                                        enabled -> Component.literal(enabled ? "高斯凸起" : "同心环"),
                                        waterSimGaussianSource > 0.5f)
                                        .withValues(false, true)
                                        .create(Component.literal("波源形状"),
                                                        (button, enabled) -> waterSimGaussianSource = enabled ? 1.0f
                                                                        : 0.0f));
                        this.addOptionRow(cloudSlider("波场阻尼", 0.0, 3.0, 0.05,
                                        waterSimDampingScale, "%.2f 倍", value -> waterSimDampingScale = (float) value));
                        this.addOptionRow(cloudSlider("波场传播速度", 0.0, 2.0, 0.05,
                                        waterSimPropagationSpeed, "%.2f 倍",
                                        value -> waterSimPropagationSpeed = (float) value));
                        // 2026-11-21 顾问轮1：雨滴涟漪独立滑条已删——细雨环层与 sim 大滴
                        // 统一走降雨页「雨波纹明显度」/「雨波纹大小」（RainRippleSettings）。
                        // waterSimRainRippleScale 字段与 JSON 键保留（存档兼容，只读往返）。
                        this.group("次表面散射");
                        this.addOptionRow(cloudSlider("水体散射强度", 0.0, 2.0, 0.05,
                                        waterSssStrength, "%.2f 倍", value -> waterSssStrength = (float) value));
                        this.addOptionRow(cloudSlider("散射光程", 0.0, 1.0, 0.05,
                                        waterSssNonlinear, "%.2f", value -> waterSssNonlinear = (float) value));
                        this.addOptionRow(cloudSlider("前向散射", 0.0, 0.95, 0.05,
                                        waterSssPhaseG, "%.2f", value -> waterSssPhaseG = (float) value));

                        this.group("破浪与短波");
                        this.addOptionRow(cloudSlider("破浪强度", 0.0, 3.0, 0.05,
                                        waterFftChoppiness, "%.2f", value -> waterFftChoppiness = (float) value));
                        this.addOptionRow(cloudSlider("短波细节", 0.0, 3.0, 0.05,
                                        waterFftDetail, "%.2f", value -> waterFftDetail = (float) value));
                        this.section = PAGE_WATER;
                }

                this.section = PAGE_WATER;

                AbstractSliderButton ambientBrightnessSlider = new AbstractSliderButton(
                                0,
                                0,
                                310,
                                20,
                                Component.empty(),
                                this.pendingNoDirectLightAmbient) {

                        {
                                this.updateMessage();
                        }

                        @Override
                        protected void updateMessage() {

                                double snapped = Math.round(
                                                this.value * 10000.0) / 10000.0;

                                this.setMessage(
                                                Component.literal(
                                                                String.format(
                                                                                java.util.Locale.ROOT,
                                                                                "无直射光环境亮度: %.4f",
                                                                                snapped)));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double snapped = Math.round(
                                this.value * 10000.0) / 10000.0;

                                this.value = snapped;

                                RTXSettingsScreen.this.pendingNoDirectLightAmbient = (float) snapped;

                                this.updateMessage();
                                });
                        }
                };

                this.addOptionRow(
                                ambientBrightnessSlider);

                AbstractSliderButton pomDepthSlider = new AbstractSliderButton(
                                0,
                                0,
                                310,
                                20,
                                Component.empty(),
                                this.pendingPOMDepth / 0.20) {

                        {
                                this.updateMessage();
                        }

                        private double snappedDepth() {
                                return Math.round(
                                                this.value *
                                                                0.20 *
                                                                100.0)
                                                / 100.0;
                        }

                        @Override
                        protected void updateMessage() {
                                double depth = this.snappedDepth();

                                this.setMessage(
                                                Component.literal(
                                                                String.format(
                                                                                java.util.Locale.ROOT,
                                                                                "视差深度: %.2f",
                                                                                depth)));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double depth = this.snappedDepth();

                                this.value = depth / 0.20;

                                RTXSettingsScreen.this.pendingPOMDepth = (float) depth;

                                this.updateMessage();
                                });
                        }
                };

                this.section = PAGE_WATER;

                // 2026-11-21 精简批：「树叶次表面散射」收进本页高级折叠（在下方）。

                AbstractSliderButton localLightDistanceSlider = new AbstractSliderButton(
                                0,
                                0,
                                310,
                                20,
                                Component.empty(),
                                (this.pendingLocalLightMaxDistance - 0.25) / 1.75) {

                        {
                                this.updateMessage();
                        }

                        // 2026-10-31：滑杆语义从"最远距离（格）"改成**整体系数**。
                        // 每个光源方块在 local_light_profile.glsl 里有各自的基础传播距离，
                        // 这里只统一缩放（0.25x ~ 2.00x），乘积仍由着色器封顶 30 格。
                        private double snappedScale() {
                                return 0.25 +
                                                Math.round(
                                                                this.value * 175.0) / 100.0;
                        }

                        @Override
                        protected void updateMessage() {
                                double scale = this.snappedScale();

                                this.setMessage(
                                                Component.literal(
                                                                String.format(
                                                                                java.util.Locale.ROOT,
                                                                                "本地光距离系数: %.2fx (封顶30格)",
                                                                                scale)));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double scale = this.snappedScale();

                                this.value = (scale - 0.25) / 1.75;

                                RTXSettingsScreen.this.pendingLocalLightMaxDistance = (float) scale;

                                this.updateMessage();
                                });
                        }
                };

                // 2026-12-06 页面精简：本地光距离系数移入底部高级折叠。

                AbstractSliderButton localLightIntensitySlider = new AbstractSliderButton(
                                0,
                                0,
                                310,
                                20,
                                Component.empty(),
                                this.pendingLocalLightIntensity / 4.0) {

                        {
                                this.updateMessage();
                        }

                        private double snappedIntensity() {
                                return Math.round(
                                                this.value * 80.0) / 20.0;
                        }

                        @Override
                        protected void updateMessage() {
                                double intensity = this.snappedIntensity();

                                this.setMessage(
                                                Component.literal(
                                                                String.format(
                                                                                java.util.Locale.ROOT,
                                                                                "整体光源亮度系数: %.2fx",
                                                                                intensity)));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double intensity = this.snappedIntensity();

                                this.value = intensity / 4.0;

                                RTXSettingsScreen.this.pendingLocalLightIntensity = (float) intensity;

                                this.updateMessage();
                                });
                        }
                };

                if (this.page == PAGE_ADV_WATER) {
                        this.section = this.page;

                        this.group("材质与反射");
                        this.addOptionRow(pomDepthSlider);
                        this.group("局部光源");
                        this.addOptionRow(localLightDistanceSlider);
                        this.addOptionRow(localLightIntensitySlider);
                        this.addOptionRow(CycleButton.builder(
                                        enabled -> Component.literal(enabled ? "开" : "关"),
                                        this.pendingLocalLightShapeShadow)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("光源外形投影"),
                                                        (button, enabled) -> this.pendingLocalLightShapeShadow = enabled));

                        CycleButton<Boolean> armorMetalButton = CycleButton.builder(
                                        enabled -> Component.literal(
                                                        enabled ? "开" : "关"),
                                        this.pendingArmorMetal)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("盔甲金属反射"),
                                                        (button, enabled) -> this.pendingArmorMetal = enabled);

                        this.group("材质与反射");
                        this.addOptionRow(
                                        armorMetalButton);

                        this.addOptionRow(cloudSlider("镜面弹射层数", 1, RTXSettingsConfig.MAX_MIRROR_BOUNCES, 1,
                                        postMirrorBounceCount, "%.0f 层",
                                        value -> postMirrorBounceCount = (int) (float) value));

                        CycleButton<Boolean> pomSamplingButton = CycleButton.builder(
                                        sharp -> Component.literal(
                                                        sharp ? "锐利（单纹素）" : "平滑（双线性）"),
                                        this.pendingPOMSharp)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("视差采样"),
                                                        (button, sharp) -> this.pendingPOMSharp = sharp);

                        this.addOptionRow(
                                        pomSamplingButton);

                        CycleButton<Boolean> subsurfaceButton = CycleButton.builder(
                                        trueSss -> Component.literal(
                                                        trueSss
                                                                        ? "真次表面散射（天光透射）"
                                                                        : "太阳背光（仅直射）"),
                                        this.pendingTrueSubsurfaceScattering)
                                        .withValues(false, true)
                                        .create(
                                                        Component.literal("树叶次表面散射"),
                                                        (button, trueSss) -> this.pendingTrueSubsurfaceScattering = trueSss);

                        this.addOptionRow(
                                        subsurfaceButton);

                        this.section = PAGE_WATER;
                }

                if (this.page == PAGE_ADV_WATER) {
                        this.section = this.page;
                        this.group("局部光源");
                        final AbstractSliderButton dynamicLightIntensitySlider = new AbstractSliderButton(
                                        0,
                                        0,
                                        310,
                                        20,
                                        Component.empty(),
                                        this.pendingDynamicLightIntensity / 4.0) {

                                {
                                        this.updateMessage();
                                }

                                private double snappedIntensity() {
                                        return Math.round(
                                                        this.value * 80.0) / 20.0;
                                }

                                @Override
                                protected void updateMessage() {
                                        double intensity = this.snappedIntensity();

                                        this.setMessage(
                                                        Component.literal(
                                                                        intensity <= 0.0
                                                                                        ? "移动光源: 关"
                                                                                        : String.format(
                                                                                                        java.util.Locale.ROOT,
                                                                                                        "移动光源强度: %.2fx",
                                                                                                        intensity)));
                                }

                                @Override
                                protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double intensity = this.snappedIntensity();

                                this.value = intensity / 4.0;

                                RTXSettingsScreen.this.pendingDynamicLightIntensity = (float) intensity;

                                this.updateMessage();
                                });
                        }
                        };

                        this.addOptionRow(
                                        dynamicLightIntensitySlider);

                        this.section = PAGE_WATER;
                }
        }

        private void addPostOptions() {
                this.section = PAGE_POST;

                // =====================================================
                // 2026-11-16 UI 审计：曝光链归位。
                //
                // HDR / 自动曝光 / 曝光补偿 / 自动曝光强度 原来散在两处：前三项在
                // 「材质与画面」页末尾，强度在后处理页中段。它们和色调映射是同一条
                // 显示链（rr_display_post.comp：AeState.exposureEV 施加 EV，然后乘
                // 通道增益，1108 起才做 gamma 与分级），所以按**渲染顺序**排在一起：
                //
                // 曝光 → 色调映射 → 快速调整（分级之前）→ 泛光 → 精细分级（折叠）
                //
                // 只搬控件与标题；参数车道、存档字段、JNI 调用全部不改名。
                // =====================================================

                this.group("色彩诊断（临时）");
                CycleButton<Integer> colorDiagnosticButton = CycleButton.builder(
                                mode -> Component.literal(switch (mode) {
                                        case 1 -> "原设置测量";
                                        case 2 -> "中性对照";
                                        default -> "关闭（原设置）";
                                }), this.pendingColorDiagnosticMode)
                                .withValues(0, 1, 2)
                                .create(Component.literal("色彩诊断"),
                                                (button, mode) -> this.pendingColorDiagnosticMode = mode);
                colorDiagnosticButton.active = NativeVulkan.isLoaded();
                this.addOptionRow(colorDiagnosticButton);
                if (this.section == this.page) {
                        Button colorDiagnosticInfo = Button.builder(
                                        Component.literal("中性旁路调色；保留 AE、映射、天空"), button -> {
                                        })
                                        .width(Math.max(80, this.sidebarPanelWidth() - 16)).build();
                        colorDiagnosticInfo.active = false;
                        this.addOptionRow(colorDiagnosticInfo);
                }

                this.group("");
                CycleButton<Boolean> hdrButton = CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                this.pendingHDR)
                                .withValues(false, true)
                                .create(Component.literal("HDR"),
                                                (button, enabled) -> this.pendingHDR = enabled);

                this.addOptionRow(hdrButton);

                CycleButton<Boolean> autoExposureButton = CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                this.pendingAutoExposureEnabled)
                                .withValues(false, true)
                                .create(Component.literal("自动曝光"),
                                                (button, enabled) -> this.pendingAutoExposureEnabled = enabled);

                this.addOptionRow(autoExposureButton);

                // 2026-11-28 步骤0（HDR 可观测性）：HDR 状态行 —— 实时显示当前到底
                // 输出 PQ 还是回退 SDR（及原因）。全宽单行，放在 [HDR, 自动曝光] 下方，
                // 不参与左右配对；文本在 tick() 里逐帧刷新。
                if (this.section == this.page) {
                        this.hdrStatusLine = Button.builder(Component.literal(""), button -> {
                        })
                                        .bounds(0, 0, Math.max(80, this.sidebarPanelWidth() - 16), 20)
                                        .build();
                        this.hdrStatusLine.active = false;
                        this.refreshHDRStatusLine();
                        this.addOptionRow(this.hdrStatusLine);
                }

                AbstractSliderButton exposureCompSlider = new AbstractSliderButton(
                                0,
                                0,
                                310,
                                20,
                                Component.empty(),
                                (this.pendingAutoExposureCompensation + 2.0) / 4.0) {

                        {
                                this.updateMessage();
                        }

                        private double snappedEV() {
                                return Math.round(
                                                (this.value * 4.0 - 2.0) *
                                                                10.0)
                                                / 10.0;
                        }

                        @Override
                        protected void updateMessage() {
                                double ev = this.snappedEV();

                                this.setMessage(
                                                Component.literal(
                                                                String.format(
                                                                                java.util.Locale.ROOT,
                                                                                "曝光补偿: %+.1f EV",
                                                                                ev)));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double ev = this.snappedEV();

                                this.value = (ev + 2.0) / 4.0;

                                RTXSettingsScreen.this.pendingAutoExposureCompensation = (float) ev;

                                this.updateMessage();
                                });
                        }
                };

                this.addOptionRow(exposureCompSlider);

                this.addOptionRow(CycleButton.builder(
                                mode -> postTonemapLabel(mode), this.postTonemapMode)
                                .withValues(0, 1, 2, 3, 4, 5, 6)
                                .create(Component.literal("色彩映射"),
                                                (button, value) -> this.postTonemapMode = value));
                // 2026-11-29 重写：显示变换顺序 = 曝光 → 白平衡 → 色调映射 → 分级空间
                // （对比度 / 饱和度 / 精细分级）→ 输出编码（SDR gamma / HDR PQ）。
                // 下面滑条按这个顺序排列；锐化对最终输出编码值做，SDR / HDR 同一口径。
                this.group("对比度与锐化");
                this.addOptionRow(cloudSlider("对比度", 0.5, 2.0, 0.05,
                                postContrast, "%.2f 倍", value -> postContrast = (float) value));
                this.addOptionRow(CycleButton.builder(
                                mode -> Component.literal(mode == 1 ? "保高光 S 曲线" : "旧版线性（兼容）"),
                                this.postContrastCurve)
                                .withValues(1, 0)
                                .create(Component.literal("对比度算法"),
                                                (button, value) -> this.postContrastCurve = value));
                this.addOptionRow(cloudSlider("饱和度", 0.0, 2.0, 0.05,
                                postSaturation, "%.2f 倍", value -> postSaturation = (float) value));
                this.addOptionRow(cloudSlider("Gamma", 1.8, 2.6, 0.02,
                                postGamma, "%.2f", value -> postGamma = (float) value));
                this.addOptionRow(cloudSlider("自适应锐化 (RCAS)", 0.0, 1.0, 0.05,
                                postSharpenStrength, "%.2f (0=关)", value -> postSharpenStrength = (float) value));

                this.group("曝光、增益与泛光");

                // 自动曝光幅度：0 = AE 不动（只剩手动 EV），1 = 完全按测光结果曝光。
                // 直接缩放 AE 施加的 EV（rr_ae_adapt.comp 闭环内），不再有"域换算"。
                this.addOptionRow(cloudSlider("自动曝光幅度", 0.0, 1.0, 0.05,
                                postExposureStrength, "%.2f", value -> postExposureStrength = (float) value));
                this.addOptionRow(cloudSlider("通道增益 R", 0.25, 2.5, 0.01,
                                postGainR, "%.2f", value -> postGainR = (float) value));
                this.addOptionRow(cloudSlider("通道增益 G", 0.25, 2.5, 0.01,
                                postGainG, "%.2f", value -> postGainG = (float) value));
                this.addOptionRow(cloudSlider("通道增益 B", 0.25, 2.5, 0.01,
                                postGainB, "%.2f", value -> postGainB = (float) value));
                this.addOptionRow(cloudSlider("泛光强度", 0.0, 2.0, 0.05,
                                postBloomStrength, "%.2f (0=关)", value -> postBloomStrength = (float) value));

                // =====================================================
                // 2026-11-29 色彩管理组
                //
                // 与「精细分级」分工明确：这一组是**色彩管理**（输入白 → 显示白的适配、
                // 显示域的边界），不是艺术调色。
                // · 色温/色调 —— 线性域白平衡（Bradford CAT），6500 K + 0 = 单位阵零影响；
                // · HDR 参考白 / 峰值 —— 原来写死在着色器里的编译期常量，现在可调；
                // · 色域压缩 —— 只动越出显示立方体的像素，域内逐位不变；
                // · 输出抖动 —— 消色带的三角抖动倍率（0 关 / 1 现状 / 2 加倍）。
                // =====================================================

                this.group("白平衡与显示");
                this.addOptionRow(cloudSlider("白平衡 色温", 2000, 15000, 50,
                                colorManageKelvin, "%.0f K", value -> colorManageKelvin = (float) value));
                this.addOptionRow(cloudSlider("白平衡 色调", -1.0, 1.0, 0.01,
                                colorManageTint, "%+.2f (+绿/−洋红)", value -> colorManageTint = (float) value));
                this.addOptionRow(cloudSlider("HDR 参考白 (纸白)", 80, 500, 1,
                                hdrReferenceWhiteNits, "%.0f nit", value -> hdrReferenceWhiteNits = (float) value));
                this.addOptionRow(cloudSlider("HDR 峰值亮度", 400, 4000, 50,
                                hdrPeakNits, "%.0f nit", value -> hdrPeakNits = (float) value));
                this.addOptionRow(cloudSlider("色域压缩（出域柔化）", 0.0, 1.0, 0.05,
                                gamutCompress, "%.2f (0=关)", value -> gamutCompress = (float) value));
                this.addOptionRow(cloudSlider("输出抖动", 0.0, 2.0, 0.05,
                                postDitherScale, "%.2f (1=现状)", value -> postDitherScale = (float) value));

                // =====================================================
                // 2026-12-09 镜头效果组（开关制：rr_camera_fx.comp + 胶片颗粒）
                // =====================================================

                this.group("镜头效果");
                this.addOptionRow(this.camFxToggleButton("景深（自动对焦）", this.camFxDofEnabled,
                                value -> this.camFxDofEnabled = value));
                this.addOptionRow(this.camFxToggleButton("运动模糊", this.camFxMotionBlurEnabled,
                                value -> this.camFxMotionBlurEnabled = value));
                this.addOptionRow(this.camFxToggleButton("边缘色差", this.camFxAberrationEnabled,
                                value -> this.camFxAberrationEnabled = value));
                this.addOptionRow(this.camFxToggleButton("热浪抖动", this.camFxHeatHazeEnabled,
                                value -> this.camFxHeatHazeEnabled = value));
                this.addOptionRow(this.camFxToggleButton("镜头雨滴", this.camFxWetLensEnabled,
                                value -> this.camFxWetLensEnabled = value));
                this.addOptionRow(this.camFxToggleButton("镜头光晕", this.camFxLensFlareEnabled,
                                value -> this.camFxLensFlareEnabled = value));
                this.addOptionRow(this.camFxToggleButton("镜头污渍", this.camFxLensDirtEnabled,
                                value -> this.camFxLensDirtEnabled = value));
                this.addOptionRow(this.camFxToggleButton("胶片颗粒", this.camFxFilmGrainEnabled,
                                value -> this.camFxFilmGrainEnabled = value));

                // =====================================================
                // 2026-11-16 UI 审计：色彩分级从独立页并回后处理页。
                //
                // 两条调色链本来就在同一个着色器里串联（rr_display_post.comp：通道
                // 增益 → 1108 gamma → 1110 饱和度 → 1132 起 CDL/分离色调/暗角），
                // 拆成两页只会让人以为它们是替代关系。现在同页、按渲染顺序、24 项
                // 默认折叠。
                //
                // 注意：这里**没有删**「通道增益 / 对比度 / 饱和度」。它们与 CDL 的
                // Gain / 对比 / 自然饱和度分别位于「色调映射前」和「gamma 后」，
                // 不是同一个算子的两份入口；删掉会给已有存档留下改不到的隐藏值。
                // =====================================================
                this.section = PAGE_POST;

                this.addPageLink(PAGE_ADV_COLOR_GRADE);

                if (this.page == PAGE_ADV_COLOR_GRADE) {
                        this.section = this.page;

                        this.addOptionRow(Button.builder(
                                        Component.literal("预设：冰岛 · 冷寂"),
                                        button -> this.applyColorGradePreset(PRESET_ICELAND))
                                        .width(150).build());
                        this.addOptionRow(Button.builder(
                                        Component.literal("预设：格陵兰 · 极夜"),
                                        button -> this.applyColorGradePreset(PRESET_GREENLAND))
                                        .width(150).build());
                        this.addOptionRow(Button.builder(
                                        Component.literal("预设：晨雾 · 苍灰"),
                                        button -> this.applyColorGradePreset(PRESET_MIST))
                                        .width(150).build());
                        this.addOptionRow(Button.builder(
                                        Component.literal("预设：复位（中性）"),
                                        button -> this.applyColorGradePreset(PRESET_NEUTRAL))
                                        .width(150).build());

                        float[] cgValues = RTXSettingsConfig.getColorGradeSettings().toParamArray();
                        for (int cgIndex = 0; cgIndex < RTXSettingsConfig.COLOR_GRADE_LABELS.length; ++cgIndex) {
                                if (cgIndex == 0) {
                                        this.group("曝光与黑白场");
                                }
                                if (cgIndex == 5) {
                                        this.group("通道调色");
                                }
                                if (cgIndex == 14) {
                                        this.group("分离色调");
                                }
                                if (cgIndex == 18) {
                                        this.group("饱和度与暗角");
                                }

                                final int cgSlot = cgIndex;
                                final float[] cgRange = RTXSettingsConfig.COLOR_GRADE_RANGES[cgSlot];
                                final String cgFormat = cgRange[2] >= 1.0f ? "%.0f"
                                                : (cgRange[2] >= 0.01f ? "%.2f" : "%.3f");
                                this.addOptionRow(cloudSlider(RTXSettingsConfig.COLOR_GRADE_LABELS[cgSlot],
                                                cgRange[0], cgRange[1], cgRange[2], cgValues[cgSlot], cgFormat,
                                                value -> {
                                                        float[] next = RTXSettingsConfig.getColorGradeSettings()
                                                                        .toParamArray();
                                                        next[cgSlot] = (float) value;
                                                        RTXSettingsConfig.ColorGradeSettings updated = new RTXSettingsConfig.ColorGradeSettings(
                                                                        next);
                                                        if (!NativeVulkan.isLoaded()
                                                                        || NativeVulkan.setColorGradeParams(
                                                                                        updated.toParamArray())) {
                                                                RTXSettingsConfig.setColorGradeSettings(updated);
                                                        }
                                                }));
                        }

                        this.section = PAGE_POST;
                }
        }

        // 2026-11-07：applyPendingSettings 里每个 record 的紧凑构造器都会做范围校验，
        // 一旦某个值越界就抛 IllegalArgumentException —— 而按钮回调没有 try/catch，
        // 结果是"点了应用、界面没报错、设置却没保存"，下次打开又回到旧值
        // （RTAO 关档 =5 就是这么暴露的）。这里兜一层：至少把异常打到 stderr 里，
        // 而不是静默中断。
        private void applyPendingSettingsSafe() {
                this.applyPendingSettingsSafe(true);
        }

        private void applyPendingSettingsSafe(boolean flushToDisk) {
                try {
                        this.applyPendingSettings(flushToDisk);
                } catch (RuntimeException ex) {
                        System.err.println("[RTX CONFIG] apply aborted: " + ex);
                        ex.printStackTrace();
                } finally {
                        // 即使中途某组抛异常，前面已写入 Config 的组也必须落盘，不能整批丢弃。
                        if (flushToDisk) {
                                try {
                                        RTXSettingsConfig.flush();
                                } catch (RuntimeException flushEx) {
                                        flushEx.printStackTrace();
                                }
                        }
                }
        }

        private void applyPendingSettings(boolean flushToDisk) {

                boolean allApplied = true;
                final RTXSettingsConfig.CloudSettings cloudSettingsBefore = RTXSettingsConfig.getCloudSettings();
                final RTXSettingsConfig.CirrusSettings cirrusSettingsBefore = RTXSettingsConfig.getCirrusSettings();

                final boolean reflexAvailable = NativeVulkan.isLoaded()
                                && NativeVulkan.isReflexAvailable();

                if (reflexAvailable) {
                        if (NativeVulkan.setReflexMode(
                                        this.pendingReflexMode)) {
                                RTXSettingsConfig.setReflexMode(
                                                this.pendingReflexMode);
                        } else {
                                this.pendingReflexMode = NativeVulkan.getReflexMode();

                                allApplied = false;
                        }
                }

                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setFGFrameSync(
                                                this.pendingFGFrameSync)) {
                        RTXSettingsConfig.setFGFrameSyncEnabled(
                                        this.pendingFGFrameSync);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setFGRefreshCapEnabled(
                                                this.pendingFGRefreshCap)) {
                        RTXSettingsConfig.setFGRefreshCapEnabled(
                                        this.pendingFGRefreshCap);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.setSLDevPluginsEnabled(
                                this.pendingSLDevPlugins);

                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setFGMultiplier(
                                                this.pendingFGMultiplier)) {
                        RTXSettingsConfig.setFGMultiplier(
                                        this.pendingFGMultiplier);
                } else {
                        this.pendingFGMultiplier = RTXSettingsConfig.getFGMultiplier();

                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setFGBaseFrameLimit(
                                                this.pendingFGBaseFrameLimit)) {
                        RTXSettingsConfig.setFGBaseFrameLimit(
                                        this.pendingFGBaseFrameLimit);
                } else {
                        this.pendingFGBaseFrameLimit = RTXSettingsConfig.getFGBaseFrameLimit();

                        allApplied = false;
                }

                RTXSettingsConfig.setSerEnabled(
                                this.pendingSerEnabled);

                if (!NativeVulkan.isLoaded()) {
                        RTXSettingsConfig.setMotionVectorsEnabled(
                                        this.pendingMotionVectors);
                } else {
                        this.pendingMotionVectors = NativeVulkan.setMotionVectorScaleMode(
                                        this.pendingMotionVectors);

                        RTXSettingsConfig.setMotionVectorsEnabled(
                                        this.pendingMotionVectors);
                }

                RTXSettingsConfig.setEntityArmorMetalEnabled(
                                this.pendingArmorMetal);

                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setRRMode(
                                                this.pendingRRMode)) {
                        RTXSettingsConfig.setRRMode(
                                        this.pendingRRMode);
                } else {
                        this.pendingRRMode = NativeVulkan.getRRMode();

                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setCustomUpscalePercent(
                                                this.pendingCustomUpscalePercent)) {
                        RTXSettingsConfig.setCustomUpscalePercent(
                                        this.pendingCustomUpscalePercent);
                } else {
                        this.pendingCustomUpscalePercent = NativeVulkan.getCustomUpscalePercent();
                        allApplied = false;
                }

                // 2026-12-05：降噪器选择。native 不可用时只落配置（下次启动生效）。
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setDenoiserMode(
                                                this.pendingDenoiserMode)) {
                        RTXSettingsConfig.setDenoiserMode(
                                        this.pendingDenoiserMode);
                } else {
                        this.pendingDenoiserMode = NativeVulkan.getDenoiserMode();
                        allApplied = false;
                }

                // 2026-12-29：ReSTIR PT Enhanced 近中场 GI 开关（0=关 / 1=标准 / 2=极致）。
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setRestirPtGiMode(
                                                this.pendingRestirPtGiMode)) {
                        RTXSettingsConfig.setRestirPtGiMode(
                                        this.pendingRestirPtGiMode);
                } else {
                        this.pendingRestirPtGiMode = NativeVulkan.getRestirPtGiMode();
                        allApplied = false;
                }

                final boolean upscalerApplied = !NativeVulkan.isLoaded() ||
                                NativeVulkan.setUpscalerMode(RTXSettingsConfig.UPSCALER_MODE_RR);

                if (upscalerApplied) {
                        RTXSettingsConfig.setUpscalerMode(RTXSettingsConfig.UPSCALER_MODE_RR);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.PerformanceSettings updatedPerformance = new RTXSettingsConfig.PerformanceSettings(
                                this.pendingAoNearSamples,
                                this.pendingAoMidSamples,
                                this.pendingGiBounces,
                                this.pendingSunShadowSamples,
                                this.pendingLocalLightRisCandidates,
                                this.pendingLocalLightAreaSamples,
                                this.pendingWaterReflectionInterval,
                                this.pendingGlossyFullDistance,
                                this.pendingDynamicRtasInterval,
                                this.pendingMaxRtParticles,
                                this.pendingRtSpp,
                                this.pendingVolumetricRestir);
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setPerformanceSettings(updatedPerformance)) {
                        RTXSettingsConfig.setPerformanceSettings(updatedPerformance);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.setRainSettings(
                                new RTXSettingsConfig.RainSettings(
                                                this.pendingRainOpacity,
                                                this.pendingRainStreakLength,
                                                this.pendingRainBrightness,
                                                this.pendingRainWidth,
                                                this.pendingRainDensityScale));

                RTXSettingsConfig.setSnowSettings(
                                new RTXSettingsConfig.SnowSettings(
                                                this.pendingSnowSize,
                                                this.pendingSnowDensity,
                                                this.pendingSnowOpacity,
                                                this.pendingSnowBrightness,
                                                this.pendingSnowFallSpeed,
                                                this.pendingSnowSway));

                RTXSettingsConfig.RainWallSettings updatedRainWall = new RTXSettingsConfig.RainWallSettings(
                                this.pendingRainWallEnabled,
                                this.pendingRainWallWetness,
                                this.pendingRainWallDripDensity,
                                this.pendingRainWallDripSpeed,
                                this.pendingRainWallDripSize,
                                this.pendingRainWallDripBump,
                                this.pendingRainWallDistance);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setRainWallSettings(
                                updatedRainWall.enabled(),
                                updatedRainWall.wetness(),
                                updatedRainWall.dripDensity(),
                                updatedRainWall.dripSpeed(),
                                updatedRainWall.dripSize(),
                                updatedRainWall.dripBump(),
                                updatedRainWall.distance())) {
                        RTXSettingsConfig.setRainWallSettings(updatedRainWall);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.GalaxySettings updatedGalaxy = new RTXSettingsConfig.GalaxySettings(
                                this.pendingGalaxyScale,
                                this.pendingGalaxyTiltDegrees,
                                this.pendingGalaxyYawDegrees,
                                this.pendingGalaxyMix);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setGalaxySettings(
                                updatedGalaxy.scale(),
                                updatedGalaxy.tiltDegrees(),
                                updatedGalaxy.yawDegrees(),
                                updatedGalaxy.mix())) {
                        RTXSettingsConfig.setGalaxySettings(updatedGalaxy);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.WaterStyleSettings updatedWaterStyle = new RTXSettingsConfig.WaterStyleSettings(
                                this.pendingWaterStyleWaveScale,
                                this.pendingWaterStyleTintMix,
                                this.pendingWaterStyleDensityScale,
                                this.pendingWaterStyleCausticStrength,
                                this.pendingWaterStyleWaveSpeed,
                                this.pendingWaterStyleSwellScale,
                                this.pendingWaterStyleMidScale,
                                this.pendingWaterStyleFineScale);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setWaterStyleSettings(
                                updatedWaterStyle.waveScale(),
                                updatedWaterStyle.tintMix(),
                                updatedWaterStyle.densityScale(),
                                updatedWaterStyle.causticStrength(),
                                updatedWaterStyle.waveSpeed(),
                                updatedWaterStyle.swellScale(),
                                updatedWaterStyle.midScale(),
                                updatedWaterStyle.fineScale())) {
                        RTXSettingsConfig.setWaterStyleSettings(updatedWaterStyle);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.WaterWaveSettings updatedWaterWave = new RTXSettingsConfig.WaterWaveSettings(
                                waterWaveCalibration, waterWaveStrength, waterWaveBlend,
                                waterReflectCausticStrength);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setWaterWaveParams(updatedWaterWave.toParamArray())) {
                        RTXSettingsConfig.setWaterWaveSettings(updatedWaterWave);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.WaterSssSettings updatedWaterSss = new RTXSettingsConfig.WaterSssSettings(
                                waterSssNonlinear, waterSssBoost, waterSssPhaseG, waterSssStrength);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setWaterSssParams(updatedWaterSss.toParamArray())) {
                        RTXSettingsConfig.setWaterSssSettings(updatedWaterSss);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.WaterSimWaveSettings updatedWaterSimWave = new RTXSettingsConfig.WaterSimWaveSettings(
                                waterSimSpongeWidth, waterSimGaussianSource,
                                waterSimDampingScale, waterSimPropagationSpeed,
                                waterSimRainRippleScale);
                if (!NativeVulkan.isLoaded()
                                || NativeVulkan.setWaterSimWaveParams(updatedWaterSimWave.toParamArray())) {
                        RTXSettingsConfig.setWaterSimWaveSettings(updatedWaterSimWave);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.WaterWaveShapeSettings updatedWaterWaveShape = new RTXSettingsConfig.WaterWaveShapeSettings(
                                waterWaveLengthScale, waterWaveDirection, waterWaveCrestSharpness,
                                waterWaveWarpStrength);
                if (!NativeVulkan.isLoaded()
                                || NativeVulkan.setWaterWaveShapeParams(updatedWaterWaveShape.toParamArray())) {
                        RTXSettingsConfig.setWaterWaveShapeSettings(updatedWaterWaveShape);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.WaterWaveAflSettings updatedWaterAfl = new RTXSettingsConfig.WaterWaveAflSettings(
                                waterWaveSpacing, waterWaveFoam, waterWaveSpray);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setWaterWaveAflParams(updatedWaterAfl.toParamArray())) {
                        RTXSettingsConfig.setWaterWaveAflSettings(updatedWaterAfl);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.WaterFftSettings updatedWaterFft = new RTXSettingsConfig.WaterFftSettings(
                                waterFftEnabled, waterFftAmplitude, waterFftChoppiness,
                                waterFftTilePeriod, waterFftDetail,
                                waterFftSwellWeight, waterFftDetailWeight, waterFftWindSpeed,
                                0);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setWaterFftParams(updatedWaterFft.toParamArray())) {
                        RTXSettingsConfig.setWaterFftSettings(updatedWaterFft);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.WindSettings updatedWind = new RTXSettingsConfig.WindSettings(
                                windAngleDeg, windStrength, windGust);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setWindParams(updatedWind.toParamArray())) {
                        RTXSettingsConfig.setWindSettings(updatedWind);
                } else {
                        allApplied = false;
                }
                int effectiveTlasCull = postTlasCullDistance;
                if (effectiveTlasCull == 0 && this.minecraft != null) {
                        effectiveTlasCull = Math.min(512, Math.max(64,
                                        this.minecraft.options.renderDistance().get() * 16 * 5 / 4));
                }
                RTXSettingsConfig.PostProcessingSettings updatedPost = new RTXSettingsConfig.PostProcessingSettings(
                                postTonemapMode, postExposureStrength, postContrast,
                                postSaturation, postGamma, postMirrorBounceCount,
                                postTlasCullDistance, postTlasFrustumCullMargin,
                                postRrFarCloudDistance);
                // 2026-11-29：16 lane 纯后处理（见 NativeVulkan.setPostProcessingParams），
                // 剔除参数走 setRayTracingCullParams。
                // 2026-11-30：lane 组由 buildPostDisplayParams() 统一构造（tick 实时预览同源）。
                if (!NativeVulkan.isLoaded() || NativeVulkan.setPostProcessingParams(
                                this.buildPostDisplayParams())) {
                        RTXSettingsConfig.setPostProcessingSettings(updatedPost);
                        RTXSettingsConfig.setPostBloomStrength(this.postBloomStrength);
                        RTXSettingsConfig.setPostGains(this.postGainR, this.postGainG, this.postGainB);
                        RTXSettingsConfig.setPostSharpenStrength(this.postSharpenStrength);
                        RTXSettingsConfig.setColorManageKelvin(this.colorManageKelvin);
                        RTXSettingsConfig.setColorManageTint(this.colorManageTint);
                        RTXSettingsConfig.setHdrReferenceWhiteNits(this.hdrReferenceWhiteNits);
                        RTXSettingsConfig.setHdrPeakNits(this.hdrPeakNits);
                        RTXSettingsConfig.setGamutCompress(this.gamutCompress);
                        RTXSettingsConfig.setPostDitherScale(this.postDitherScale);
                        final float f0 = this.camFxDofEnabled ? 1.0f : 0.0f;
                        final float f1 = this.camFxMotionBlurEnabled ? 1.0f : 0.0f;
                        final float f2 = this.camFxAberrationEnabled ? 1.0f : 0.0f;
                        final float f3 = this.camFxHeatHazeEnabled ? 1.0f : 0.0f;
                        final float f4 = this.camFxWetLensEnabled ? 1.0f : 0.0f;
                        final float f5 = this.camFxLensFlareEnabled ? 1.0f : 0.0f;
                        final float f6 = this.camFxLensDirtEnabled ? 1.0f : 0.0f;
                        final float f7 = this.camFxFilmGrainEnabled ? 1.0f : 0.0f;
                        if (!NativeVulkan.isLoaded() || NativeVulkan.setCameraFxParams(
                                        f0, f1, f2, f3, f4, f5, f6, f7)) {
                                RTXSettingsConfig.setCamFxValue(0, f0);
                                RTXSettingsConfig.setCamFxValue(1, f1);
                                RTXSettingsConfig.setCamFxValue(2, f2);
                                RTXSettingsConfig.setCamFxValue(3, f3);
                                RTXSettingsConfig.setCamFxValue(4, f4);
                                RTXSettingsConfig.setCamFxValue(5, f5);
                                RTXSettingsConfig.setCamFxValue(6, f6);
                                RTXSettingsConfig.setCamFxValue(7, f7);
                        } else {
                                allApplied = false;
                        }
                } else {
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setPostContrastCurve(this.postContrastCurve)) {
                        RTXSettingsConfig.setPostContrastCurve(this.postContrastCurve);
                } else {
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setRayTracingCullParams(
                                updatedPost.mirrorBounceCount(), effectiveTlasCull, postTlasFrustumCullMargin)) {
                        // 剔除参数已落 native；updatedPost 在上面的成功分支里写回配置。
                } else {
                        allApplied = false;
                }
                if (NativeVulkan.isLoaded() &&
                                !NativeVulkan.setRrGuideSettings(true, postRrFarCloudDistance)) {
                        this.postRrFarCloudDistance = (int) NativeVulkan.getRrFarCloudDistance();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudResFloorPercent(
                                this.pendingCloudResFloorPercent)) {
                        RTXSettingsConfig.setCloudResFloorPercent(
                                        this.pendingCloudResFloorPercent);
                } else {
                        this.pendingCloudResFloorPercent = NativeVulkan.getCloudResFloorPercent();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudNeuralSrStrength(
                                this.pendingCloudNeuralSrStrength)) {
                        RTXSettingsConfig.setCloudNeuralSrStrength(
                                        this.pendingCloudNeuralSrStrength);
                } else {
                        this.pendingCloudNeuralSrStrength = NativeVulkan.getCloudNeuralSrStrength();
                        allApplied = false;
                }
                boolean useYunjingBand = pendingDynamicSkyCloudMode == 1 && pendingYunjing[0] != 0;
                float split = useYunjingBand ? pendingYunjingBand : pendingCloudFarBandSplitDistance;
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudFarBandSplitDistance(split)) {
                        RTXSettingsConfig.setCloudFarBandSplitDistance(pendingCloudFarBandSplitDistance);
                        RTXSettingsConfig.setYunjingFarBandDistance(pendingYunjingBand);
                } else {
                        if (useYunjingBand) pendingYunjingBand = NativeVulkan.getCloudFarBandSplitDistance();
                        else pendingCloudFarBandSplitDistance = NativeVulkan.getCloudFarBandSplitDistance();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudFogCoupling(
                                this.pendingCloudFogCoupling)) {
                        RTXSettingsConfig.setCloudFogCoupling(
                                        this.pendingCloudFogCoupling);
                } else {
                        this.pendingCloudFogCoupling = NativeVulkan.getCloudFogCoupling();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setFogNeuralMsStrength(
                                this.pendingFogNeuralMsStrength)) {
                        RTXSettingsConfig.setFogNeuralMsStrength(
                                        this.pendingFogNeuralMsStrength);
                } else {
                        this.pendingFogNeuralMsStrength = NativeVulkan.getFogNeuralMsStrength();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudVirgaStrength(
                                this.pendingCloudVirgaStrength)) {
                        RTXSettingsConfig.setCloudVirgaStrength(
                                        this.pendingCloudVirgaStrength);
                } else {
                        this.pendingCloudVirgaStrength = NativeVulkan.getCloudVirgaStrength();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudAlpenglowContrast(
                                this.pendingCloudAlpenglowContrast)) {
                        RTXSettingsConfig.setCloudAlpenglowContrast(
                                        this.pendingCloudAlpenglowContrast);
                } else {
                        this.pendingCloudAlpenglowContrast = NativeVulkan.getCloudAlpenglowContrast();
                        allApplied = false;
                }
                var cirrus = new RTXSettingsConfig.CirrusSettings(
                                pendingCirrusEnabled, pendingCirrusAltitude, pendingCirrusCoverageBias,
                                pendingCirrusDensity, pendingCirrusScale, pendingCirrusStretch,
                                pendingCirrusSpeed, pendingCirrusBrightness);
                if (!NativeVulkan.isLoaded() || NativeVulkan.applyCirrusSettings(cirrus)) {
                        RTXSettingsConfig.setCirrusSettings(cirrus);
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudDriftSpeedMul(
                                this.pendingCloudDriftSpeedMul)) {
                        RTXSettingsConfig.setCloudDriftSpeedMul(
                                        this.pendingCloudDriftSpeedMul);
                } else {
                        this.pendingCloudDriftSpeedMul = NativeVulkan.getCloudDriftSpeedMul();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudMorphMode(
                                this.pendingCloudMorphMode)) {
                        RTXSettingsConfig.setCloudMorphMode(
                                        this.pendingCloudMorphMode);
                } else {
                        this.pendingCloudMorphMode = NativeVulkan.getCloudMorphMode();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setDynamicSkyCloudMode(
                                this.pendingDynamicSkyCloudMode)) {
                        RTXSettingsConfig.setDynamicSkyCloudMode(
                                        this.pendingDynamicSkyCloudMode);
                } else {
                        this.pendingDynamicSkyCloudMode = NativeVulkan.getDynamicSkyCloudMode();
                        allApplied = false;
                }
                RTXSettingsConfig.setSkyWeatherPreset(this.pendingSkyWeatherPreset);
                RTXSettingsConfig.setSkyWeatherMinutes(this.pendingSkyWeatherMinutes);
                RTXSettingsConfig.setUdwTransitionSeconds(this.pendingUdwTransitionSeconds);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudAnvilStrength(
                                this.pendingCloudAnvilStrength)) {
                        RTXSettingsConfig.setCloudAnvilStrength(
                                        this.pendingCloudAnvilStrength);
                } else {
                        this.pendingCloudAnvilStrength = NativeVulkan.getCloudAnvilStrength();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudWaveDeckStrength(
                                this.pendingCloudWaveDeckStrength)) {
                        RTXSettingsConfig.setCloudWaveDeckStrength(
                                        this.pendingCloudWaveDeckStrength);
                } else {
                        this.pendingCloudWaveDeckStrength = NativeVulkan.getCloudWaveDeckStrength();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudSh1Strength(
                                this.pendingCloudSh1Strength)) {
                        RTXSettingsConfig.setCloudSh1Strength(
                                        this.pendingCloudSh1Strength);
                } else {
                        this.pendingCloudSh1Strength = NativeVulkan.getCloudSh1Strength();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudMieOpticsStrength(
                                this.pendingCloudMieOpticsStrength)) {
                        RTXSettingsConfig.setCloudMieOpticsStrength(
                                        this.pendingCloudMieOpticsStrength);
                } else {
                        this.pendingCloudMieOpticsStrength = NativeVulkan.getCloudMieOpticsStrength();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudCrepuscularStrength(
                                this.pendingCloudCrepuscularStrength)) {
                        RTXSettingsConfig.setCloudCrepuscularStrength(
                                        this.pendingCloudCrepuscularStrength);
                } else {
                        this.pendingCloudCrepuscularStrength = NativeVulkan.getCloudCrepuscularStrength();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudOrographicStrength(
                                this.pendingCloudOrographicStrength)) {
                        RTXSettingsConfig.setCloudOrographicStrength(
                                        this.pendingCloudOrographicStrength);
                } else {
                        this.pendingCloudOrographicStrength = NativeVulkan.getCloudOrographicStrength();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudTurbulenceBoil(
                                this.pendingCloudTurbulenceBoil)) {
                        RTXSettingsConfig.setCloudTurbulenceBoil(
                                        this.pendingCloudTurbulenceBoil);
                } else {
                        this.pendingCloudTurbulenceBoil = NativeVulkan.getCloudTurbulenceBoil();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudConvectionSpeed(
                                this.pendingCloudConvectionSpeed)) {
                        RTXSettingsConfig.setCloudConvectionSpeed(
                                        this.pendingCloudConvectionSpeed);
                } else {
                        this.pendingCloudConvectionSpeed = NativeVulkan.getCloudConvectionSpeed();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudTemporalMode(
                                this.pendingCloudTemporalMode)) {
                        RTXSettingsConfig.setCloudTemporalMode(
                                        this.pendingCloudTemporalMode);
                } else {
                        this.pendingCloudTemporalMode = NativeVulkan.getCloudTemporalMode();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudClusterBreakup(
                                this.pendingCloudClusterBreakup)) {
                        RTXSettingsConfig.setCloudClusterBreakup(
                                        this.pendingCloudClusterBreakup);
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudCurvature(
                                this.pendingCloudCurvature)) {
                        RTXSettingsConfig.setCloudCurvature(
                                        this.pendingCloudCurvature);
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudBacklitSilverLining(
                                this.pendingCloudBacklitSilverLining)) {
                        RTXSettingsConfig.setCloudBacklitSilverLining(
                                        this.pendingCloudBacklitSilverLining);
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudOnlineResidual(
                                this.pendingCloudOnlineResidual)) {
                        RTXSettingsConfig.setCloudOnlineResidual(
                                        this.pendingCloudOnlineResidual);
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudFarStepDensity(
                                this.pendingCloudFarStepDensity)) {
                        RTXSettingsConfig.setCloudFarStepDensity(
                                        this.pendingCloudFarStepDensity);
                } else {
                        this.pendingCloudFarStepDensity = NativeVulkan.getCloudFarStepDensity();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setGiRoulette(
                                this.pendingGiRoulette)) {
                        RTXSettingsConfig.setGiRoulette(
                                        this.pendingGiRoulette);
                } else {
                        this.pendingGiRoulette = NativeVulkan.getGiRoulette();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setPathGuiding(
                                this.pendingPathGuiding)) {
                        RTXSettingsConfig.setPathGuiding(
                                        this.pendingPathGuiding);
                } else {
                        this.pendingPathGuiding = NativeVulkan.getPathGuiding();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setDirectLightMode(
                                this.pendingDirectLightMode)) {
                        RTXSettingsConfig.setDirectLightMode(
                                        this.pendingDirectLightMode);
                } else {
                        this.pendingDirectLightMode = NativeVulkan.getDirectLightMode();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setIndirectMode(
                                this.pendingIndirectMode)) {
                        RTXSettingsConfig.setIndirectMode(
                                        this.pendingIndirectMode);
                } else {
                        this.pendingIndirectMode = NativeVulkan.getIndirectMode();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setSparseRatePercent(
                                this.pendingSparseRatePercent)) {
                        RTXSettingsConfig.setSparseRatePercent(
                                        this.pendingSparseRatePercent);
                } else {
                        this.pendingSparseRatePercent = NativeVulkan.getSparseRatePercent();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setMotionDebugView(
                                this.pendingMotionDebugView)) {
                        RTXSettingsConfig.setMotionDebugView(
                                        this.pendingMotionDebugView);
                } else {
                        this.pendingMotionDebugView = NativeVulkan.getMotionDebugView();
                        allApplied = false;
                }

                RTXSettingsConfig.CloudHpSettings updatedCloudHp = new RTXSettingsConfig.CloudHpSettings(
                                RTXSettingsConfig.getCloudHpSettings().toParamArray());
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudHpParams(updatedCloudHp.toParamArray())) {
                        RTXSettingsConfig.setCloudHpSettings(updatedCloudHp);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.CloudSettings updatedClouds = new RTXSettingsConfig.CloudSettings(
                                this.pendingCloudEnabled,
                                this.pendingCloudBottom,
                                this.pendingCloudThickness,
                                this.pendingCloudCoverage,
                                this.pendingCloudDensity,
                                this.pendingCloudDetailStrength,

                                this.pendingCloudQuality,
                                this.pendingCloudSize,
                                this.pendingCloudDistribution,
                                this.pendingCloudBaseFeather,
                                this.pendingCloudSunlightStrength);

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudFadeFollowsRrMode(
                                this.pendingCloudFadeFollowsRrMode)) {
                        RTXSettingsConfig.setCloudFadeFollowsRrMode(
                                        this.pendingCloudFadeFollowsRrMode);
                } else {
                        this.pendingCloudFadeFollowsRrMode = RTXSettingsConfig.isCloudFadeFollowsRrMode();
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudDensityRandom(
                                this.pendingCloudDensityRandomEnabled,
                                this.pendingCloudDensityRandomMin)) {
                        RTXSettingsConfig.setCloudDensityRandomEnabled(
                                        this.pendingCloudDensityRandomEnabled);
                        RTXSettingsConfig.setCloudDensityRandomMin(
                                        this.pendingCloudDensityRandomMin);
                } else {
                        this.pendingCloudDensityRandomEnabled = RTXSettingsConfig.isCloudDensityRandomEnabled();
                        this.pendingCloudDensityRandomMin = RTXSettingsConfig.getCloudDensityRandomMin();
                        allApplied = false;
                }
                RTXSettingsConfig.CloudMsSettings updatedCloudMs = new RTXSettingsConfig.CloudMsSettings(
                                msPhiIntensity, msPhiDepthPow, msPhiDepthBias, msOctaveStrength);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudMsParams(updatedCloudMs.toParamArray())) {
                        RTXSettingsConfig.setCloudMsSettings(updatedCloudMs);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudPhiSettings updatedCloudPhi = new RTXSettingsConfig.CloudPhiSettings(
                                phiBoundaryConfidence, phiMsBuildScale, phiCompress, phiConeRatio);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudPhiParams(updatedCloudPhi.toParamArray())) {
                        RTXSettingsConfig.setCloudPhiSettings(updatedCloudPhi);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudShapeSettings updatedCloudShape = new RTXSettingsConfig.CloudShapeSettings(
                                shapeBottomSmoothHeight, shapeBottomSmoothPow, shapeTwoTierThreshold,
                                shapeLightErosion);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudShapeParams(updatedCloudShape.toParamArray())) {
                        RTXSettingsConfig.setCloudShapeSettings(updatedCloudShape);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudMoonSettings updatedCloudMoon = new RTXSettingsConfig.CloudMoonSettings(
                                moonStrength, moonPhase);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudMoonParams(updatedCloudMoon.toParamArray())) {
                        RTXSettingsConfig.setCloudMoonSettings(updatedCloudMoon);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudShape2Settings updatedCloudShape2 = new RTXSettingsConfig.CloudShape2Settings(
                                shapeDetailScale, shapeDetailContrast, shapeProfileCurve);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudShape2Params(updatedCloudShape2.toParamArray())) {
                        RTXSettingsConfig.setCloudShape2Settings(updatedCloudShape2);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudAmbientSettings updatedCloudAmbient = new RTXSettingsConfig.CloudAmbientSettings(
                                ambTopMul, ambBottomMul, ambSunSide, ambHueFollow);
                if (!NativeVulkan.isLoaded()
                                || NativeVulkan.setCloudAmbientParams(updatedCloudAmbient.toParamArray())) {
                        RTXSettingsConfig.setCloudAmbientSettings(updatedCloudAmbient);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudPhysicsSettings updatedCloudPhysics = new RTXSettingsConfig.CloudPhysicsSettings(
                                cloudGroundAlbedo,
                                cloudGroundBounce, cloudSunlightResidual, cloudPhaseFloor);
                if (!NativeVulkan.isLoaded()
                                || NativeVulkan.setCloudPhysicsParams(updatedCloudPhysics.toParamArray())) {
                        RTXSettingsConfig.setCloudPhysicsSettings(updatedCloudPhysics);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudMs2Settings updatedCloudMs2 = new RTXSettingsConfig.CloudMs2Settings(
                                ms2ScatterTint, ms2Octaves, ms2Attenuation, ms2Eccentricity);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudMs2Params(updatedCloudMs2.toParamArray())) {
                        RTXSettingsConfig.setCloudMs2Settings(updatedCloudMs2);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudProfileSettings updatedCloudProfile = new RTXSettingsConfig.CloudProfileSettings(
                                profileType, profileTypeSpread);
                if (!NativeVulkan.isLoaded()
                                || NativeVulkan.setCloudProfileParams(updatedCloudProfile.toParamArray())) {
                        RTXSettingsConfig.setCloudProfileSettings(updatedCloudProfile);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudDetailSettings updatedCloudDetail = new RTXSettingsConfig.CloudDetailSettings(
                                wispyStrength, wispyEdgeWidth, wispyReach, wispyTopHeight);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudDetailParams(updatedCloudDetail.toParamArray())) {
                        RTXSettingsConfig.setCloudDetailSettings(updatedCloudDetail);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudTemporalSettings updatedCloudTemporal = new RTXSettingsConfig.CloudTemporalSettings(
                                cloudSkyVisibilityStrength, cloudSkyVisibilitySteps, cloudTemporalDampStrength,
                                cloudBottomOcclusion);
                if (!NativeVulkan.isLoaded()
                                || NativeVulkan.setCloudTemporalParams(updatedCloudTemporal.toParamArray())) {
                        RTXSettingsConfig.setCloudTemporalSettings(updatedCloudTemporal);
                } else {
                        allApplied = false;
                }
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudSettings(
                                updatedClouds.enabled(),
                                updatedClouds.bottom(),
                                updatedClouds.thickness(),
                                updatedClouds.coverage(),
                                updatedClouds.density(),
                                updatedClouds.detailStrength(),

                                updatedClouds.quality(),
                                updatedClouds.size(),
                                updatedClouds.distribution(),
                                updatedClouds.baseFeather(),
                                updatedClouds.sunlightStrength())) {
                        RTXSettingsConfig.setCloudSettings(updatedClouds);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.VolumetricFogSettings updatedFog = new RTXSettingsConfig.VolumetricFogSettings(
                                this.pendingFogEnabled,
                                this.pendingFogDensity,
                                this.pendingFogHeight,
                                this.pendingFogScaleHeight,
                                this.pendingFogAnisotropy,
                                this.pendingFogSunStrength,
                                this.pendingFogAmbientStrength,
                                this.pendingFogMaxDistance,
                                this.pendingFogStartDistance,
                                this.pendingFogSunSteps,
                                this.pendingFogRainBoost);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setVolumetricFogSettings(
                                updatedFog.enabled(),
                                updatedFog.density(),
                                updatedFog.height(),
                                updatedFog.scaleHeight(),
                                updatedFog.anisotropy(),
                                updatedFog.sunStrength(),
                                updatedFog.ambientStrength(),
                                updatedFog.maxDistance(),
                                updatedFog.startDistance(),
                                updatedFog.sunSteps(),
                                updatedFog.rainBoost())) {
                        RTXSettingsConfig.setVolumetricFogSettings(updatedFog);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.FogGroundMistSettings updatedFogGroundMist = new RTXSettingsConfig.FogGroundMistSettings(
                                this.pendingFogGroundMistEnabled,
                                this.pendingFogGroundMistHeight,
                                this.pendingFogGroundMistExtinction,
                                this.pendingFogGroundMistDistance,
                                this.pendingFogGroundMistSpeed);
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setFogGroundMistParams(updatedFogGroundMist.toParamArray())) {
                        RTXSettingsConfig.setFogGroundMistSettings(updatedFogGroundMist);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.CloudGapSettings updatedCloudGap = new RTXSettingsConfig.CloudGapSettings(
                                this.pendingCloudGapEnabled,
                                this.pendingCloudGapStrength,
                                this.pendingCloudGapWidth);
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setCloudGapParams(updatedCloudGap.toParamArray())) {
                        RTXSettingsConfig.setCloudGapSettings(updatedCloudGap);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.RainRippleSettings updatedRipple = new RTXSettingsConfig.RainRippleSettings(
                                this.pendingRainRippleSize,
                                this.pendingRainRippleStrength,
                                this.pendingPuddleRippleStrength);
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setRainRippleParams(updatedRipple.toParamArray())) {
                        RTXSettingsConfig.setRainRippleSettings(updatedRipple);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.FogOpticsSettings updatedOptics = new RTXSettingsConfig.FogOpticsSettings(
                                this.pendingFogCurlStrength,
                                this.pendingFogTintR,
                                this.pendingFogTintG,
                                this.pendingFogTintB);
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setFogOpticsParams(updatedOptics.toParamArray())) {
                        RTXSettingsConfig.setFogOpticsSettings(updatedOptics);
                } else {
                        allApplied = false;
                }

                // 2026-11-13：玻璃光学焦散设置已删除（用户要求整体回退焦散）

                RTXSettingsConfig.CloudAerialSettings updatedCloudAerial = new RTXSettingsConfig.CloudAerialSettings(
                                pendingCloudAerialStrength,
                                groundAerialStrength,
                                groundAerialOcclusion);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudAerialParams(updatedCloudAerial.toParamArray())) {
                        RTXSettingsConfig.setCloudAerialSettings(updatedCloudAerial);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudWeatherStyleSettings updatedWeatherStyle = new RTXSettingsConfig.CloudWeatherStyleSettings(
                                pendingCloudStormDarkness,
                                pendingCloudLightningStrength,
                                pendingCloudSunsetWarmth,
                                pendingCloudWeatherCoupling);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudSkyHueParams(updatedWeatherStyle.toParamArray())) {
                        RTXSettingsConfig.setCloudWeatherStyleSettings(updatedWeatherStyle);
                } else {
                        allApplied = false;
                }
                RTXSettingsConfig.CloudLight2Settings updatedLight2 = new RTXSettingsConfig.CloudLight2Settings(
                                pendingCloudPowderEffect,
                                pendingCloudSilverSpread,
                                pendingCloudSharpness,
                                pendingCloudBaseErosion);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudLight2Params(updatedLight2.toParamArray())) {
                        RTXSettingsConfig.setCloudLight2Settings(updatedLight2);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.VolumetricLightSettings updatedGodRays = new RTXSettingsConfig.VolumetricLightSettings(
                                this.pendingGodRayEnabled,
                                this.pendingGodRaySteps,
                                this.pendingGodRayOcclusionSamples,
                                this.pendingGodRayIntensity,
                                this.pendingGodRayReprojection);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setVolumetricLightSettings(
                                updatedGodRays.enabled(),
                                updatedGodRays.steps(),
                                updatedGodRays.occlusionSamples(),
                                updatedGodRays.intensity())) {
                        RTXSettingsConfig.setVolumetricLightSettings(updatedGodRays);
                        if (NativeVulkan.isLoaded() &&
                                        !NativeVulkan.setGodRayReprojection(updatedGodRays.reprojection())) {
                                allApplied = false;
                        }
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.SunVisualSettings updatedSunVisuals = new RTXSettingsConfig.SunVisualSettings(
                                this.pendingSunDiskLuminance,
                                this.pendingSunAngularDiameterDegrees, this.pendingSolarPreset, this.pendingSunDiffuseStrength);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setSunVisualSettings(
                                updatedSunVisuals.diskLuminance(),
                                updatedSunVisuals.angularDiameterDegrees(), updatedSunVisuals.preset().hemisphere,
                                updatedSunVisuals.diffuseStrength())) {
                        RTXSettingsConfig.setSunVisualSettings(updatedSunVisuals);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.PhysicalAtmosphereSettings updatedAtmo = new RTXSettingsConfig.PhysicalAtmosphereSettings(
                                this.pendingAtmoRayleighScale,
                                this.pendingAtmoMieDensityScale,
                                this.pendingAtmoMieAnisotropy,
                                this.pendingAtmoOzoneScale,
                                this.pendingAtmoMultiScatterScale,
                                this.pendingAtmoAerialPerspectiveScale,
                                this.pendingAtmoNightAirglowScale,
                                this.pendingRainSkyDimScale,
                                this.pendingStarIntensity);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setPhysicalAtmosphereSettings(
                                updatedAtmo.rayleighScale(),
                                updatedAtmo.mieDensityScale(),
                                updatedAtmo.mieAnisotropy(),
                                updatedAtmo.ozoneScale(),
                                updatedAtmo.multiScatterScale(),
                                updatedAtmo.aerialPerspectiveScale(),
                                updatedAtmo.nightAirglowScale(),
                                updatedAtmo.rainSkyDimScale(),
                                updatedAtmo.starIntensity())) {
                        RTXSettingsConfig.setPhysicalAtmosphereSettings(updatedAtmo);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setMoonSettings(
                                this.pendingMoonLightFloor,
                                this.pendingMoonDaylightDim)) {
                        RTXSettingsConfig.setMoonLightFloor(this.pendingMoonLightFloor);
                        RTXSettingsConfig.setMoonDaylightDim(this.pendingMoonDaylightDim);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setFogMoodSettings(
                                this.pendingFogShapeStrength,
                                this.pendingFogDawnBoost)) {
                        RTXSettingsConfig.setFogShapeStrength(this.pendingFogShapeStrength);
                        RTXSettingsConfig.setFogDawnBoost(this.pendingFogDawnBoost);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setPowderStrength(
                                this.pendingPowderStrength)) {
                        RTXSettingsConfig.setPowderStrength(
                                        this.pendingPowderStrength);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setAuroraBrightness(
                                this.pendingAuroraBrightness)) {
                        RTXSettingsConfig.setAuroraBrightness(
                                        this.pendingAuroraBrightness);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setAuroraFlowSpeed(
                                this.pendingAuroraFlowSpeed)) {
                        RTXSettingsConfig.setAuroraFlowSpeed(
                                        this.pendingAuroraFlowSpeed);
                } else {
                        allApplied = false;
                }

                // 2026-11-02 屏幕空间降级链。native 失败时回滚 pending（与其它项同口径）。
                if (!NativeVulkan.isLoaded() || NativeVulkan.setSSPTRange(
                                this.pendingSsptRange)) {
                        RTXSettingsConfig.setSsptRange(
                                        this.pendingSsptRange);
                } else {
                        this.pendingSsptRange = RTXSettingsConfig.getSsptRange();
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setSSRRange(
                                this.pendingSsrRange)) {
                        RTXSettingsConfig.setSsrRange(
                                        this.pendingSsrRange);

                        // 1..11 会被硬性约束抬到 12，滑条读数必须跟着回写，
                        // 否则界面上仍显示"5 区块"而实际是 12
                        this.pendingSsrRange = RTXSettingsConfig.getSsrRange();
                } else {
                        this.pendingSsrRange = RTXSettingsConfig.getSsrRange();
                        allApplied = false;
                }

                // 2026-11-03 RT 光泽射线总开关
                if (!NativeVulkan.isLoaded() || NativeVulkan.setRTGlossyEnabled(
                                this.pendingRtGlossy)) {
                        RTXSettingsConfig.setRTGlossyEnabled(
                                        this.pendingRtGlossy);
                } else {
                        this.pendingRtGlossy = RTXSettingsConfig.isRTGlossyEnabled();
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudSunForwardScattering(
                                this.pendingCloudSunForwardScattering)) {
                        RTXSettingsConfig.setCloudSunForwardScattering(
                                        this.pendingCloudSunForwardScattering);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudSunReddening(
                                this.pendingCloudSunReddening)) {
                        RTXSettingsConfig.setCloudSunReddening(
                                        this.pendingCloudSunReddening);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudTopStretch(
                                this.pendingCloudTopStretch)) {
                        RTXSettingsConfig.setCloudTopStretch(
                                        this.pendingCloudTopStretch);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudDetileStrength(
                                this.pendingCloudDetileStrength)) {
                        RTXSettingsConfig.setCloudDetileStrength(
                                        this.pendingCloudDetileStrength);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudType(this.pendingCloudType)) {
                        // 2026-11-07：native 对旧出厂值 0.35 做了 0.35→0.8 的迁移
                        // （JniSettings.cpp 的 setCloudType），存档若继续存 0.35，界面读数
                        // 就和实际跑的 0.8 不一致。这里按 native 回读值落存档。
                        if (NativeVulkan.isLoaded()) {
                                this.pendingCloudType = NativeVulkan.getCloudType();
                        }
                        RTXSettingsConfig.setCloudType(this.pendingCloudType);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudErosionScale(
                                this.pendingCloudErosionScale)) {
                        RTXSettingsConfig.setCloudErosionScale(this.pendingCloudErosionScale);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudWeatherScale(
                                this.pendingCloudWeatherScale)) {
                        RTXSettingsConfig.setCloudWeatherScale(this.pendingCloudWeatherScale);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudSilver(this.pendingCloudSilver)) {
                        RTXSettingsConfig.setCloudSilver(this.pendingCloudSilver);
                } else {
                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudViewDistance(
                                this.pendingCloudViewDistance)) {
                        RTXSettingsConfig.setCloudViewDistance(this.pendingCloudViewDistance);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.CloudMarchSettings updatedCloudMarch = new RTXSettingsConfig.CloudMarchSettings(
                                msAdaptiveLightRange, msTwoTierStep, msMeanReproject,
                                msFarFadeDistance);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setCloudMarchParams(updatedCloudMarch.toParamArray())) {
                        RTXSettingsConfig.setCloudMarchSettings(updatedCloudMarch);
                } else {
                        allApplied = false;
                }

                RTXSettingsConfig.WaterParamsSettings updatedWaterParams = new RTXSettingsConfig.WaterParamsSettings(
                                wpCrestBacklit, wpCausticDispersion, wpCausticDepthDiffusion,
                                wpPhysicalPhase);
                if (!NativeVulkan.isLoaded() || NativeVulkan.setWaterParams(updatedWaterParams.toParamArray())) {
                        RTXSettingsConfig.setWaterParamsSettings(updatedWaterParams);
                } else {
                        allApplied = false;
                }

                // 2026-11-07：补 !isLoaded() 逃逸 —— 原来 native 未就绪时 set 必然失败，
                // 走失败分支把 pending 回滚成旧值，这一项等于永远不生效。
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setNoDirectLightAmbient(
                                                this.pendingNoDirectLightAmbient)) {
                        RTXSettingsConfig.setNoDirectLightAmbient(
                                        this.pendingNoDirectLightAmbient);
                } else {
                        this.pendingNoDirectLightAmbient = NativeVulkan.getNoDirectLightAmbient();

                        allApplied = false;
                }

                // 2026-11-07：补 !isLoaded() 逃逸 —— 原来 native 未就绪时 set 必然失败，
                // 走失败分支把 pending 回滚成旧值，这一项等于永远不生效。
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setPOMDepth(
                                                this.pendingPOMDepth)) {
                        RTXSettingsConfig.setPOMDepth(
                                        this.pendingPOMDepth);
                } else {
                        this.pendingPOMDepth = NativeVulkan.getPOMDepth();

                        allApplied = false;
                }

                // 2026-11-07：补 !isLoaded() 逃逸 —— 原来 native 未就绪时 set 必然失败，
                // 走失败分支把 pending 回滚成旧值，这一项等于永远不生效。
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setPOMSharp(
                                                this.pendingPOMSharp)) {
                        RTXSettingsConfig.setPOMSharp(
                                        this.pendingPOMSharp);
                } else {
                        this.pendingPOMSharp = NativeVulkan.getPOMSharp();

                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setMaterialReflectCausticStrength(
                                                this.pendingMaterialReflectCausticStrength)) {
                        RTXSettingsConfig.setMaterialReflectCausticStrength(
                                        this.pendingMaterialReflectCausticStrength);
                } else {
                        this.pendingMaterialReflectCausticStrength =
                                        NativeVulkan.getMaterialReflectCausticStrength();

                        allApplied = false;
                }

                // 2026-11-07：原写法是 `if(!set(...)) { 把 pending 回滚成 native 旧值 }`，
                // native 未就绪时 set 必然失败 ⇒ 这一项永远不生效。改成"只在 native
                // 就绪且真的失败时才回滚"，成功则写进存档（此前它根本没有存档字段）。
                if (NativeVulkan.isLoaded() &&
                                !NativeVulkan.setGiNearRate(
                                                this.pendingGiNearRate)) {
                        this.pendingGiNearRate = NativeVulkan.getGiNearRate();

                        allApplied = false;
                } else {
                        RTXSettingsConfig.setGiNearRate(this.pendingGiNearRate);
                }

                // 2026-11-07：同上，改成"只在 native 就绪且真失败时回滚"，成功写存档。
                if (NativeVulkan.isLoaded() &&
                                !NativeVulkan.setGlossyRoughLod(
                                                this.pendingGlossyRoughLod)) {
                        this.pendingGlossyRoughLod = NativeVulkan.getGlossyRoughLod();

                        allApplied = false;
                } else {
                        RTXSettingsConfig.setGlossyRoughLod(this.pendingGlossyRoughLod);
                }

                float[] upload = RTXSettingsConfig.cloudShapeUpload(pendingYunjing);
                boolean shapeApplied = true;
                if (NativeVulkan.isLoaded()) {
                        for (int i = 0; i < upload.length; i++) {
                                shapeApplied &= NativeVulkan.setUeCloudParam(i, upload[i]);
                        }
                }
                if (shapeApplied) RTXSettingsConfig.setYunjing(pendingYunjing);
                else allApplied = false;

                // 2026-11-07：补 !isLoaded() 逃逸 —— 原来 native 未就绪时 set 必然失败，
                // 走失败分支把 pending 回滚成旧值，这一项等于永远不生效。
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setSSSMode(
                                                this.pendingTrueSubsurfaceScattering)) {
                        RTXSettingsConfig.setTrueSubsurfaceScattering(
                                        this.pendingTrueSubsurfaceScattering);
                } else {
                        this.pendingTrueSubsurfaceScattering = NativeVulkan.getSSSMode();

                        allApplied = false;
                }

                // 2026-11-07：补 !isLoaded() 逃逸 —— 原来 native 未就绪时 set 必然失败，
                // 走失败分支把 pending 回滚成旧值，这一项等于永远不生效。
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setLocalLightMaxDistance(
                                                this.pendingLocalLightMaxDistance)) {
                        RTXSettingsConfig.setLocalLightMaxDistance(
                                        this.pendingLocalLightMaxDistance);
                } else {
                        this.pendingLocalLightMaxDistance = NativeVulkan.getLocalLightMaxDistance();

                        allApplied = false;
                }

                // 2026-11-07：补 !isLoaded() 逃逸 —— 原来 native 未就绪时 set 必然失败，
                // 走失败分支把 pending 回滚成旧值，这一项等于永远不生效。
                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setLocalLightIntensity(
                                                this.pendingLocalLightIntensity)) {
                        RTXSettingsConfig.setLocalLightIntensity(
                                        this.pendingLocalLightIntensity);
                } else {
                        this.pendingLocalLightIntensity = NativeVulkan.getLocalLightIntensity();

                        allApplied = false;
                }

                if (!NativeVulkan.isLoaded() ||
                                NativeVulkan.setLocalLightShapeShadow(
                                                this.pendingLocalLightShapeShadow)) {
                        RTXSettingsConfig.setLocalLightShapeShadowEnabled(
                                        this.pendingLocalLightShapeShadow);
                } else {
                        this.pendingLocalLightShapeShadow = NativeVulkan.getLocalLightShapeShadow();
                        allApplied = false;
                }

                try {
                        RTXSettingsConfig.setDynamicLightIntensity(
                                        this.pendingDynamicLightIntensity);
                } catch (IllegalArgumentException invalidDynamicLightIntensity) {
                        this.pendingDynamicLightIntensity = RTXSettingsConfig.getDynamicLightIntensity();

                        allApplied = false;
                }

                final boolean hdrChanged = RTXSettingsConfig.isHDREnabled() != this.pendingHDR;

                if (NativeVulkan.isLoaded()) {
                        NativeVulkan.setHDREnabledNative(
                                        this.pendingHDR);

                        if (hdrChanged) {
                                NativeVulkan.hdrSwapchainDirty = true;
                        }
                }

                RTXSettingsConfig.setHDREnabled(
                                this.pendingHDR);

                if (NativeVulkan.isLoaded()) {
                        NativeVulkan.setAutoExposureEnabledNative(
                                        this.pendingAutoExposureEnabled);

                        if (!NativeVulkan.setAutoExposureCompensationNative(
                                        this.pendingAutoExposureCompensation)) {
                                this.pendingAutoExposureCompensation = NativeVulkan.getAutoExposureCompensation();

                                allApplied = false;
                        }
                }

                RTXSettingsConfig.setAutoExposureEnabled(
                                this.pendingAutoExposureEnabled);

                RTXSettingsConfig.setAutoExposureCompensation(
                                this.pendingAutoExposureCompensation);

                final boolean lodChanged =
                                RTXSettingsConfig.isBuiltinLodEnabled() != this.pendingBuiltinLodEnabled
                                                || RTXSettingsConfig.getBuiltinLodDistanceChunks() != this.pendingBuiltinLodDistanceChunks
                                                || RTXSettingsConfig.getBuiltinLodQuality() != this.pendingBuiltinLodQuality
                                                || RTXSettingsConfig.getBuiltinLodNeuralMode() != this.pendingBuiltinLodNeuralMode;
                RTXSettingsConfig.setBuiltinLodEnabled(this.pendingBuiltinLodEnabled);
                RTXSettingsConfig.setBuiltinLodDistanceChunks(this.pendingBuiltinLodDistanceChunks);
                RTXSettingsConfig.setBuiltinLodQuality(this.pendingBuiltinLodQuality);
                RTXSettingsConfig.setBuiltinLodNeuralMode(this.pendingBuiltinLodNeuralMode);
                if (lodChanged) {
                        com.example.client.lod.OrionLodManager.onSettingsChanged();
                }

                // 仅当用户真正修改了云/卷云参数时才结束原生天气预览；单纯开关设置页面保持当前预览不变。
                if (!cloudSettingsBefore.equals(RTXSettingsConfig.getCloudSettings())
                                || !cirrusSettingsBefore.equals(RTXSettingsConfig.getCirrusSettings())) {
                        ClientWeather.onManualCloudConfigApplied();
                }

                if (NativeVulkan.isLoaded()
                                && NativeVulkan.getColorDiagnosticMode() != this.pendingColorDiagnosticMode) {
                        if (NativeVulkan.setColorDiagnosticMode(this.pendingColorDiagnosticMode)) {
                                // applied
                        } else {
                                this.pendingColorDiagnosticMode = NativeVulkan.getColorDiagnosticMode();
                                allApplied = false;
                        }
                }

                if (flushToDisk) {
                        System.out.println(
                                        allApplied
                                                        ? "[RTX SETTINGS] Confirmed"
                                                        : "[RTX SETTINGS] Confirmed with native failure");

                        RTXSettingsConfig.flush();
                }
        }

        private static double customUpscaleToSlider(int percent) {
                if (percent <= 0) {
                        return 0.0;
                }
                final int clamped = Math.max(
                                RTXSettingsConfig.CUSTOM_UPSCALE_MIN,
                                Math.min(RTXSettingsConfig.CUSTOM_UPSCALE_MAX, percent));
                return (double) (clamped - 32) / 68.0;
        }

        private static int customUpscaleFromSlider(double sliderValue) {
                final int idx = (int) Math.round(sliderValue * 68.0);
                if (idx <= 0) {
                        return RTXSettingsConfig.CUSTOM_UPSCALE_OFF;
                }
                return Math.min(RTXSettingsConfig.CUSTOM_UPSCALE_MAX, 32 + idx);
        }

        private static Component qualityLabel(int mode) {
                return switch (mode) {
                        case RTXSettingsConfig.RR_MODE_PERFORMANCE -> Component.literal("Performance");
                        case RTXSettingsConfig.RR_MODE_BALANCED -> Component.literal("Balanced");
                        case RTXSettingsConfig.RR_MODE_QUALITY -> Component.literal("Quality");
                        case RTXSettingsConfig.RR_MODE_DLAA -> Component.literal("DLAA");
                        case RTXSettingsConfig.RR_MODE_ULTRA_PERFORMANCE -> Component.literal("Ultra Performance");
                        default -> Component.literal("Quality");
                };
        }

        private CycleButton<Integer> performanceButton(
                        String label,
                        int current,
                        List<Integer> values,
                        IntConsumer setter) {
                return CycleButton.builder(
                                value -> Component.literal(
                                                // 2026-11-21 精简批：删 value==5→"关闭" 的误映射。
                                                // 原生侧 aoNearSamples 0..5 都是合法采样数（5=最高档），
                                                // 没有"5=关"的语义；0 统一显示"关"。
                                                value == 0 ? "关" : Integer.toString(value)),
                                current)
                                .withValues(values)
                                .create(
                                                Component.literal(label),
                                                (button, value) -> setter.accept(value));
        }

        private void loadCloudSettings(RTXSettingsConfig.CloudSettings clouds) {
                this.pendingCloudEnabled = clouds.enabled();
                this.pendingCloudBottom = clouds.bottom();
                this.pendingCloudThickness = clouds.thickness();
                this.pendingCloudCoverage = clouds.coverage();
                this.pendingCloudDensity = clouds.density();
                this.pendingCloudDetailStrength = clouds.detailStrength();

                this.pendingCloudQuality = clouds.quality();
                this.pendingCloudSize = clouds.size();
                this.pendingCloudDistribution = clouds.distribution();
                this.pendingCloudBaseFeather = clouds.baseFeather();
                this.pendingCloudSunlightStrength = clouds.sunlightStrength();
        }

        private void loadCloudMsSettings(RTXSettingsConfig.CloudMsSettings ms) {
                this.msPhiIntensity = ms.phiIntensity();
                this.msPhiDepthPow = ms.phiDepthPow();
                this.msPhiDepthBias = ms.phiDepthBias();
                this.msOctaveStrength = ms.octaveStrength();
        }

        private void loadCloudPhiSettings(RTXSettingsConfig.CloudPhiSettings phi) {
                this.phiBoundaryConfidence = phi.boundaryConfidence();
                this.phiMsBuildScale = phi.msBuildScale();
                this.phiCompress = phi.compress();
                this.phiConeRatio = phi.coneRatio();
        }

        private void loadCloudShapeSettings(RTXSettingsConfig.CloudShapeSettings shape) {
                this.shapeBottomSmoothHeight = shape.bottomSmoothHeight();
                this.shapeBottomSmoothPow = shape.bottomSmoothPow();
                this.shapeTwoTierThreshold = shape.twoTierThreshold();
                this.shapeLightErosion = shape.lightErosion();
        }

        private void loadCloudMoonSettings(RTXSettingsConfig.CloudMoonSettings moon) {
                this.moonStrength = moon.moonStrength();
                this.moonPhase = moon.moonPhase();
        }

        private void loadCloudShape2Settings(RTXSettingsConfig.CloudShape2Settings shape2) {
                this.shapeDetailScale = shape2.detailScale();
                this.shapeDetailContrast = shape2.detailContrast();
                this.shapeProfileCurve = shape2.profileCurve();
        }

        private void loadCloudAmbientSettings(RTXSettingsConfig.CloudAmbientSettings ambient) {
                this.ambTopMul = ambient.topMultiplier();
                this.ambBottomMul = ambient.bottomMultiplier();
                this.ambSunSide = ambient.sunSideStrength();
                this.ambHueFollow = ambient.hueFollow();
        }

        private void loadCloudPhysicsSettings(RTXSettingsConfig.CloudPhysicsSettings physics) {
                this.cloudGroundAlbedo = physics.groundAlbedo();
                this.cloudGroundBounce = physics.groundBounce();
                this.cloudSunlightResidual = physics.sunlightResidual();
                this.cloudPhaseFloor = physics.phaseFloor();
        }

        private void loadCloudMs2Settings(RTXSettingsConfig.CloudMs2Settings ms2) {
                this.ms2ScatterTint = ms2.scatterTint();
                this.ms2Octaves = ms2.octaves();
                this.ms2Attenuation = ms2.attenuation();
                this.ms2Eccentricity = ms2.eccentricity();
        }

        private void loadCloudProfileSettings(RTXSettingsConfig.CloudProfileSettings profile) {
                this.profileType = profile.cloudType();
                this.profileTypeSpread = profile.typeSpread();
        }

        private void loadCloudDetailSettings(RTXSettingsConfig.CloudDetailSettings detail) {
                this.wispyStrength = detail.wispyStrength();
                this.wispyEdgeWidth = detail.wispyEdgeWidth();
                this.wispyReach = detail.wispyReach();
                this.wispyTopHeight = detail.wispyTopHeight();
        }

        private void loadCloudTemporalSettings(RTXSettingsConfig.CloudTemporalSettings temporal) {
                this.cloudSkyVisibilityStrength = temporal.skyVisibilityStrength();
                this.cloudSkyVisibilitySteps = temporal.skyVisibilitySteps();
                this.cloudTemporalDampStrength = temporal.temporalDampStrength();
                this.cloudBottomOcclusion = temporal.bottomOcclusion();
        }

        private void loadFogExtrasSettings(RTXSettingsConfig.FogExtrasSettings extras) {
                this.fogExtrasDynamicLightStrength = extras.dynamicLightStrength();
                this.fogExtrasGroundAnchorStrength = extras.groundAnchorStrength();
                this.fogExtrasSkyAmbientStrength = extras.skyAmbientStrength();
                this.fogExtrasTemporalJitterStrength = extras.temporalJitterStrength();
        }

        private void loadCloudAerialSettings(RTXSettingsConfig.CloudAerialSettings aerial) {
                this.pendingCloudAerialStrength = aerial.cloudAerialStrength();
                this.groundAerialStrength = aerial.groundAerialStrength();
                this.groundAerialOcclusion = aerial.groundAerialOcclusion();
        }

        private void loadCloudWeatherStyleSettings(RTXSettingsConfig.CloudWeatherStyleSettings weatherStyle) {
                this.pendingCloudStormDarkness = weatherStyle.stormDarkness();
                this.pendingCloudLightningStrength = weatherStyle.lightningStrength();
                this.pendingCloudSunsetWarmth = weatherStyle.sunsetWarmth();
                this.pendingCloudWeatherCoupling = weatherStyle.weatherCoupling();
        }

        private void loadCloudLight2Settings(RTXSettingsConfig.CloudLight2Settings light2) {
                this.pendingCloudPowderEffect = light2.powderEffect();
                this.pendingCloudSilverSpread = light2.silverSpread();
                this.pendingCloudSharpness = light2.sharpness();
                this.pendingCloudBaseErosion = light2.baseErosion();
        }

        private void loadCloudMarchSettings(RTXSettingsConfig.CloudMarchSettings m) {
                this.msAdaptiveLightRange = m.adaptiveLightRange();
                this.msFarFadeDistance = m.farFadeDistance();
                this.msTwoTierStep = m.twoTierStep();
                this.msMeanReproject = m.meanDepthReproject();
        }

        private void loadWaterParamsSettings(RTXSettingsConfig.WaterParamsSettings wp) {
                this.wpCrestBacklit = wp.crestBacklit();
                this.wpCausticDispersion = wp.causticDispersion();
                this.wpCausticDepthDiffusion = wp.causticDepthDiffusion();
                this.wpPhysicalPhase = wp.physicalPhase();
        }

        private void loadWaterWaveSettings(RTXSettingsConfig.WaterWaveSettings wave) {
                this.waterWaveCalibration = wave.calibration();
                this.waterWaveStrength = wave.strength();
                this.waterWaveBlend = wave.blend();
                this.waterReflectCausticStrength = wave.reflectCausticStrength();
        }

        private void loadWaterSimWaveSettings(RTXSettingsConfig.WaterSimWaveSettings sim) {
                this.waterSimSpongeWidth = sim.spongeWidth();
                this.waterSimGaussianSource = sim.gaussianSource();
                this.waterSimDampingScale = sim.dampingScale();
                this.waterSimPropagationSpeed = sim.propagationSpeed();
                this.waterSimRainRippleScale = sim.rainRippleScale();
        }

        private void loadWaterFftSettings(RTXSettingsConfig.WaterFftSettings fft) {
                this.waterFftEnabled = fft.enabled();
                this.waterFftAmplitude = fft.amplitude();
                this.waterFftChoppiness = fft.choppiness();
                this.waterFftTilePeriod = fft.tilePeriod();
                this.waterFftDetail = fft.detail();
                this.waterFftSwellWeight = fft.swellWeight();
                this.waterFftDetailWeight = fft.detailWeight();
                this.waterFftWindSpeed = fft.windSpeed();
        }

        // 2026-11-22 统一风场：读配置进界面字段（「风场」折叠组）。
        private void loadWindSettings(RTXSettingsConfig.WindSettings wind) {
                this.windAngleDeg = wind.angleDeg();
                this.windStrength = wind.strength();
                this.windGust = wind.gust();
        }

        private static final int PRESET_NEUTRAL = 0;
        private static final int PRESET_ICELAND = 1;
        private static final int PRESET_GREENLAND = 2;
        private static final int PRESET_MIST = 3;

        private static final float[] GRADE_ICELAND = {
                        0.10f, 0.015f, 0.94f, 1.05f, 0.17f,
                        0.008f, 0.014f, 0.024f,
                        0.98f, 1.00f, 1.05f,
                        0.94f, 1.00f, 1.07f,
                        195.0f, 0.32f, 215.0f, 0.15f,
                        -0.08f, 0.16f, 0.20f, 0.62f, -6.0f, 0.05f
        };

        private static final float[] GRADE_GREENLAND = {
                        -0.25f, 0.02f, 0.88f, 1.12f, 0.14f,
                        0.005f, 0.010f, 0.026f,
                        0.96f, 1.00f, 1.08f,
                        0.90f, 1.00f, 1.12f,
                        205.0f, 0.45f, 220.0f, 0.10f,
                        -0.15f, 0.10f, 0.34f, 0.50f, -10.0f, 0.02f
        };

        private static final float[] GRADE_MIST = {
                        0.20f, 0.05f, 0.85f, 0.90f, 0.20f,
                        0.030f, 0.032f, 0.036f,
                        1.00f, 1.00f, 1.00f,
                        0.98f, 1.00f, 1.02f,
                        180.0f, 0.15f, 210.0f, 0.10f,
                        -0.25f, 0.30f, 0.12f, 0.70f, 0.0f, 0.0f
        };

        // =====================================================================
        // 2026-11-21 精简批（顾问 §2.1 / §3.3 / §4.2）：云形宏滑条 + 六域一键预设。
        // 全部 Java 侧：改存档字段 + 推 native + flush + 重建页面。每组第 1 档 =
        // 2026-11-21 现役基线（"一键回家"）。HP 宏只覆盖 v5 活槽位（18-23 是死槽）。
        // =====================================================================

        private int fogStyleIndex;
        private int lightStyleIndex;
        /** HP 单槽按锚点 lerp 并钳制到该槽合法范围。 */
        private static void lerpHp(float[] hp, int slot, float lo, float hi, float u) {
                float[] range = RTXSettingsConfig.CLOUD_HP_RANGES[slot];
                float v = lo + (hi - lo) * u;
                hp[slot] = Math.min(Math.max(v, range[0]), range[1]);
        }

        /** 四个云形宏（u∈[0,1]）展开到 HP 活槽位（顾问 §2.1 公式，死槽 18-23 不碰）。 */
        private RTXSettingsConfig.CloudHpSettings expandHpMacros(
                        float uCarve, float uWispy, float uStrato, float uPhase) {
                float[] hp = RTXSettingsConfig.getCloudHpSettings().toParamArray();
                lerpHp(hp, 0, 0.55f, 0.00f, uCarve);
                lerpHp(hp, 1, 0.70f, 0.24f, uCarve);
                lerpHp(hp, 2, 0.85f, 1.50f, uCarve);
                lerpHp(hp, 12, 1.00f, 3.00f, uCarve);
                lerpHp(hp, 4, 0.40f, 0.01f, uWispy);
                lerpHp(hp, 5, 0.15f, 0.00f, uWispy);
                lerpHp(hp, 6, 0.75f, 0.83f, uWispy);
                lerpHp(hp, 7, 2.00f, 0.90f, uWispy);
                lerpHp(hp, 8, 0.45f, 2.00f, uWispy);
                lerpHp(hp, 9, 0.45f, 1.78f, uWispy);
                lerpHp(hp, 3, 0.08f, 0.015f, uStrato);
                lerpHp(hp, 13, 0.25f, 1.00f, uStrato);
                lerpHp(hp, 14, 0.35f, 1.00f, uStrato);
                lerpHp(hp, 15, 0.60f, 1.00f, uStrato);
                lerpHp(hp, 10, 2.20f, 3.00f, uStrato);
                lerpHp(hp, 11, 1.00f, 0.00f, uStrato);
                lerpHp(hp, 16, 0.85f, 1.00f, uPhase);
                lerpHp(hp, 17, 0.30f, 0.00f, uPhase);
                lerpHp(hp, 24, 0.50f, 0.88f, uPhase);
                return new RTXSettingsConfig.CloudHpSettings(hp);
        }

        private void pushHp(RTXSettingsConfig.CloudHpSettings updated) {
                if (!NativeVulkan.isLoaded()
                                || NativeVulkan.setCloudHpParams(updated.toParamArray())) {
                        RTXSettingsConfig.setCloudHpSettings(updated);
                }
        }

        /** 云形宏滑条：u 由锚点槽从现役 HP 状态反解；拖动批量覆写 HP 子集并即时下发。 */
        private AbstractWidget hpMacroSlider(
                        String label,
                        int anchorSlot, float anchorLo, float anchorHi,
                        int[] slots, float[][] anchors) {
                float[] hp = RTXSettingsConfig.getCloudHpSettings().toParamArray();
                float u = Math.clamp(
                                (hp[anchorSlot] - anchorLo) / (anchorHi - anchorLo), 0.0f, 1.0f);
                return new AbstractSliderButton(0, 0, 310, 20, Component.empty(), u) {
                        {
                                this.updateMessage();
                        }

                        @Override
                        protected void updateMessage() {
                                this.setMessage(Component.literal(label + ": " + String.format(
                                                java.util.Locale.ROOT, "%.2f", this.value)));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                float v = (float) this.value;
                                float[] next = RTXSettingsConfig.getCloudHpSettings().toParamArray();
                                for (int i = 0; i < slots.length && i < anchors.length; ++i) {
                                float lo = anchors[i][0];
                                float hi = anchors[i][1];
                                float val = lo + (hi - lo) * v;
                                float[] range = RTXSettingsConfig.CLOUD_HP_RANGES[slots[i]];
                                next[slots[i]] = Math.min(Math.max(val, range[0]), range[1]);
                                }
                                pushHp(new RTXSettingsConfig.CloudHpSettings(next));
                                this.updateMessage();
                                });
                        }
                };
        }

        /** 一键预设下拉：选中即应用（存档 + native + flush + 重建）。 */
        private CycleButton<Integer> presetCycle(
                        String label, String[] names, java.util.function.IntConsumer applier,
                        int currentIndex) {
                Integer[] values = new Integer[names.length];
                for (int i = 0; i < names.length; ++i) {
                        values[i] = i;
                }
                return CycleButton.builder(
                                i -> Component.literal(names[i]),
                                currentIndex)
                                .withValues(values)
                                .create(Component.literal(label),
                                                (button, i) -> applier.accept(i));
        }

        // —— 雾氛围（顾问 §4.2 B 表） ——

        private void applyFogStylePreset(int i) {
                final float density;
                final float height;
                final float scaleHeight;
                final float maxDistance;
                final float sunStrength;
                final float ambientStrength;
                final float shapeStrength;
                final float dawnBoost;
                final float godRayIntensity;
                final boolean groundMistEnabled;
                final float curlStrength;
                switch (i) {
                        case 1 -> {
                                density = 0.70f;
                                height = 64f;
                                scaleHeight = 40f;
                                maxDistance = 768f;
                                sunStrength = 0.85f;
                                ambientStrength = 0.90f;
                                shapeStrength = 0.55f;
                                dawnBoost = 1.35f;
                                godRayIntensity = 0.75f;
                                groundMistEnabled = false;
                                curlStrength = 0.35f;
                        }
                        case 2 -> {
                                density = 3.10f;
                                height = 72f;
                                scaleHeight = -24f;
                                maxDistance = 320f;
                                sunStrength = 1.50f;
                                ambientStrength = 2.20f;
                                shapeStrength = 1.75f;
                                dawnBoost = 2.20f;
                                godRayIntensity = 1.35f;
                                groundMistEnabled = false;
                                curlStrength = 1.05f;
                        }
                        case 3 -> {
                                density = 1.85f;
                                height = 64f;
                                scaleHeight = -32f;
                                maxDistance = 448f;
                                sunStrength = 2.80f;
                                ambientStrength = 1.40f;
                                shapeStrength = 1.40f;
                                dawnBoost = 2.50f;
                                godRayIntensity = 2.65f;
                                groundMistEnabled = false;
                                curlStrength = 0.65f;
                        }
                        default -> {
                                density = 2.00f;
                                height = 64f;
                                scaleHeight = -64f;
                                maxDistance = 384f;
                                sunStrength = 1.85f;
                                ambientStrength = 1.80f;
                                shapeStrength = 1.45f;
                                dawnBoost = 2.40f;
                                godRayIntensity = 1.80f;
                                groundMistEnabled = false;
                                curlStrength = 0.70f;
                        }
                }
                this.pendingFogDensity = density;
                this.pendingFogHeight = height;
                this.pendingFogScaleHeight = scaleHeight;
                this.pendingFogSunStrength = sunStrength;
                this.pendingFogAmbientStrength = ambientStrength;
                this.pendingFogMaxDistance = maxDistance;
                this.pendingFogShapeStrength = shapeStrength;
                this.pendingFogDawnBoost = dawnBoost;
                this.pendingGodRayIntensity = godRayIntensity;
                this.pendingFogGroundMistEnabled = groundMistEnabled;
                this.pendingFogCurlStrength = curlStrength;
                this.fogStyleIndex = i;
                this.scheduleRebuild();
        }

        private void applyLightStylePreset(int i) {
                final float rayleigh;
                final float mieDensity;
                final float mieG;
                final float ozone;
                final float aerial;
                final float airglow;
                final float sunDisk;
                final float sunAngle;
                final float noDirect;
                final float localLightBrightness;
                final float localLightRange;
                final float star;
                final float aurora;
                switch (i) {
                        case 1 -> {
                                rayleigh = 1.05f;
                                mieDensity = 1.65f;
                                mieG = 0.82f;
                                ozone = 0.90f;
                                aerial = 1.35f;
                                airglow = 1.00f;
                                sunDisk = 1.15f;
                                sunAngle = 0.65f;
                                noDirect = 0.0120f;
                                localLightBrightness = 3.00f;
                                localLightRange = 1.00f;
                                star = 1.00f;
                                aurora = 0.00f;
                        }
                        case 2 -> {
                                rayleigh = 1.20f;
                                mieDensity = 0.45f;
                                mieG = 0.76f;
                                ozone = 1.35f;
                                aerial = 0.65f;
                                airglow = 1.10f;
                                sunDisk = 1.05f;
                                sunAngle = 0.53f;
                                noDirect = 0.0100f;
                                localLightBrightness = 3.50f;
                                localLightRange = 1.10f;
                                star = 1.50f;
                                aurora = 0.40f;
                        }
                        case 3 -> {
                                rayleigh = 0.95f;
                                mieDensity = 0.70f;
                                mieG = 0.78f;
                                ozone = 1.50f;
                                aerial = 0.85f;
                                airglow = 0.65f;
                                sunDisk = 1.00f;
                                sunAngle = 0.53f;
                                noDirect = 0.0060f;
                                localLightBrightness = 4.00f;
                                localLightRange = 1.25f;
                                star = 2.00f;
                                aurora = 1.60f;
                        }
                        default -> {
                                rayleigh = 1.00f;
                                mieDensity = 1.00f;
                                mieG = 0.80f;
                                ozone = 1.00f;
                                aerial = 1.00f;
                                airglow = 1.00f;
                                sunDisk = 1.00f;
                                sunAngle = 0.53f;
                                noDirect = 0.0078f;
                                localLightBrightness = 2.00f;
                                localLightRange = 1.00f;
                                star = 1.20f;
                                aurora = 0.50f;
                        }
                }
                this.pendingAtmoRayleighScale = rayleigh;
                this.pendingAtmoMieDensityScale = mieDensity;
                this.pendingAtmoMieAnisotropy = mieG;
                this.pendingAtmoOzoneScale = ozone;
                this.pendingAtmoAerialPerspectiveScale = aerial;
                this.pendingAtmoNightAirglowScale = airglow;
                this.pendingStarIntensity = star;
                this.pendingSunDiskLuminance = sunDisk;
                this.pendingSunAngularDiameterDegrees = sunAngle;
                this.pendingNoDirectLightAmbient = noDirect;
                this.pendingLocalLightIntensity = localLightBrightness;
                this.pendingLocalLightMaxDistance = localLightRange;
                this.pendingAuroraBrightness = aurora;
                this.lightStyleIndex = i;
                this.scheduleRebuild();
        }

        private void applyColorGradePreset(int preset) {
                float[] grade = RTXSettingsConfig.DEFAULT_COLOR_GRADE.clone();

                if (preset == PRESET_ICELAND) {
                        grade = GRADE_ICELAND.clone();
                } else if (preset == PRESET_GREENLAND) {
                        grade = GRADE_GREENLAND.clone();
                } else if (preset == PRESET_MIST) {
                        grade = GRADE_MIST.clone();
                }

                RTXSettingsConfig.ColorGradeSettings updated = new RTXSettingsConfig.ColorGradeSettings(grade);
                if (!NativeVulkan.isLoaded()
                                || NativeVulkan.setColorGradeParams(updated.toParamArray())) {
                        RTXSettingsConfig.setColorGradeSettings(updated);
                }

                this.scheduleRebuild();
        }

        private static Component postTonemapLabel(int mode) {

                switch (mode) {
                        case 1:
                                return Component.literal("AgX");
                        case 2:
                                return Component.literal("PBR 中性");
                        case 3:
                                return Component.literal("ACES");
                        case 4:
                                return Component.literal("Uncharted 2");
                        case 5:
                                return Component.literal("Reinhard");
                        case 6:
                                return Component.literal("ACES 2.0");
                        default:
                                return Component.literal("Uchimura / GT");
                }
        }

        private void loadPostProcessingSettings(RTXSettingsConfig.PostProcessingSettings post) {
                this.postTonemapMode = post.tonemapMode();
                this.postExposureStrength = post.exposureStrength();
                this.postContrast = post.contrast();
                this.postContrastCurve = RTXSettingsConfig.getPostContrastCurve();
                this.postSaturation = post.saturation();
                this.postGamma = post.gamma();
                this.postMirrorBounceCount = post.mirrorBounceCount();
                this.postTlasCullDistance = post.tlasCullDistance();
                this.postTlasFrustumCullMargin = post.tlasFrustumCullMargin();
                this.postRrFarCloudDistance = post.rrFarCloudDistance();
                this.postBloomStrength = RTXSettingsConfig.getPostBloomStrength();
                this.postSharpenStrength = RTXSettingsConfig.getPostSharpenStrength();
                this.postGainR = RTXSettingsConfig.getPostGainR();
                this.postGainG = RTXSettingsConfig.getPostGainG();
                this.postGainB = RTXSettingsConfig.getPostGainB();
                this.colorManageKelvin = RTXSettingsConfig.getColorManageKelvin();
                this.colorManageTint = RTXSettingsConfig.getColorManageTint();
                this.hdrReferenceWhiteNits = RTXSettingsConfig.getHdrReferenceWhiteNits();
                this.hdrPeakNits = RTXSettingsConfig.getHdrPeakNits();
                this.gamutCompress = RTXSettingsConfig.getGamutCompress();
                this.postDitherScale = RTXSettingsConfig.getPostDitherScale();
                this.camFxDofEnabled = RTXSettingsConfig.getCamFxDof() > 0.5f;
                this.camFxMotionBlurEnabled = RTXSettingsConfig.getCamFxMotionBlur() > 0.5f;
                this.camFxAberrationEnabled = RTXSettingsConfig.getCamFxAberration() > 0.5f;
                this.camFxHeatHazeEnabled = RTXSettingsConfig.getCamFxHeatHaze() > 0.5f;
                this.camFxWetLensEnabled = RTXSettingsConfig.getCamFxWetLens() > 0.5f;
                this.camFxLensFlareEnabled = RTXSettingsConfig.getCamFxLensFlare() > 0.5f;
                this.camFxLensDirtEnabled = RTXSettingsConfig.getCamFxLensDirt() > 0.5f;
                this.camFxFilmGrainEnabled = RTXSettingsConfig.getCamFxFilmGrain() > 0.5f;
        }

        private void loadWaterWaveShapeSettings(RTXSettingsConfig.WaterWaveShapeSettings shape) {
                this.waterWaveLengthScale = shape.lengthScale();
                this.waterWaveDirection = shape.directionDegrees();
                this.waterWaveCrestSharpness = shape.crestSharpness();
                this.waterWaveWarpStrength = shape.warpStrength();
        }

        private void loadWaterWaveAflSettings(RTXSettingsConfig.WaterWaveAflSettings afl) {
                this.waterWaveSpacing = afl.spacing();
                this.waterWaveFoam = afl.foam();
                this.waterWaveSpray = afl.spray();
        }

        private void loadWaterSssSettings(RTXSettingsConfig.WaterSssSettings sss) {
                this.waterSssNonlinear = sss.nonlinear();
                this.waterSssBoost = sss.boost();
                this.waterSssPhaseG = sss.phaseG();
                this.waterSssStrength = sss.strength();
        }

        /**

         * 重新构建整页 —— 必须走 {@link #rebuildPage()}，不能裸调
         * {@code rebuildWidgets()}，而且必须延到下一 tick。
         *
         * <p>
         * 原因（2026-11-16 修「折叠展开后滚轮划不动」）：
         * </p>
         * <ul>
         * <li>{@code OptionsSubScreen.layout} 是 {@code final} 字段，
         * {@code rebuildWidgets()} 只清屏幕控件、不清 layout。于是
         * {@code init()} 会往同一个 layout 里再 {@code addTitle()} /
         * {@code addContents()} / {@code addFooter()} 一遍，屏幕上叠出
         * **两份列表**。</li>
         * <li>旧列表在下、内容少、{@code maxScrollAmount()==0}，但它先注册，
         * 而 {@code AbstractScrollArea.mouseScrolled()} 只要
         * {@code visible} 就返回 true —— 滚轮事件被旧列表吃掉，
         * 新列表永远收不到，表现就是「展开后滚轮/滚动条都划不动」。</li>
         * <li>顺带：旧列表的控件位置与新列表完全重合且先参与命中测试，
         * 点击会落到旧控件上。所以除了滚动，其它交互也会逐渐错位。</li>
         * </ul>
         *
         * <p>
         * {@code rebuildPage()} 会先 {@code layout.removeChildren()}，
         * 这样每次重建都只有一份标题/列表/页脚。
         * </p>
         */
        private void scheduleRebuild() {
                if (this.list != null) this.pageScroll.put(this.page, this.list.scrollAmount());
                if (this.minecraft != null) {
                        this.minecraft.execute(this::rebuildPage);
                } else {
                        this.rebuildPage();
                }
        }

        private static final int SIDEBAR_PADDING_LEFT = 6;
        private static final int SIDEBAR_PADDING_RIGHT = 10; // 含 6px 滚动条 + 间距

        /** Keep short labels readable at larger GUI scales. */
        private int sidebarPanelWidth() {
                return Math.min(this.width, Math.clamp(Math.round(this.width * 0.20f), 174, 280));
        }

        /** 左侧面板内单列控件宽度（扣掉左右内边距与滚动条占位）。 */
        private int sidebarWidgetWidth() {
                return Math.max(72, this.sidebarPanelWidth() - SIDEBAR_PADDING_LEFT - SIDEBAR_PADDING_RIGHT);
        }

        /** 左侧 侧边栏专用 OptionsList：整行命中区、子控件坐标与滚动条均收敛在面板内部。 */
        private final class SidebarOptionsList extends OptionsList {
                /**
                 * 绕开原版 OptionsList.Entry.extractContent 的屏幕居中硬编码（screen.width / 2 - 155），
                 * 将每个单列控件固定在左侧 面板内并随窗口尺寸同步宽度。
                 * 作为 OptionsList 子类成员，合法继承 protected 的 OptionsList.AbstractEntry。
                 */
                private final class SidebarWidgetEntry extends OptionsList.AbstractEntry {
                        private final AbstractWidget widget;

                        private SidebarWidgetEntry(AbstractWidget widget) {
                                this.widget = widget;
                                this.syncBounds();
                        }

                        void syncBounds() {
                                this.widget.setWidth(RTXSettingsScreen.this.sidebarWidgetWidth());
                                this.widget.setPosition(SIDEBAR_PADDING_LEFT, this.getContentY());
                        }

                        @Override
                        public void extractContent(
                                        GuiGraphicsExtractor guiGraphics,
                                        int mouseX,
                                        int mouseY,
                                        boolean hovered,
                                        float partialTick) {
                                this.syncBounds();
                                this.widget.extractRenderState(guiGraphics, mouseX, mouseY, partialTick);
                        }

                        @Override
                        public List<? extends GuiEventListener> children() {
                                return List.of(this.widget);
                        }

                        @Override
                        public List<? extends NarratableEntry> narratables() {
                                return List.of(this.widget);
                        }
                }

                private SidebarOptionsList() {
                        super(
                                        RTXSettingsScreen.this.minecraft,
                                        RTXSettingsScreen.this.sidebarPanelWidth(),
                                        RTXSettingsScreen.this);
                }

                private final List<AbstractWidget> common = new ArrayList<>();
                private final java.util.Map<String, List<AbstractWidget>> groups = new java.util.LinkedHashMap<>();
                private final List<AbstractWidget> links = new ArrayList<>();
                private boolean refreshRequested;

                private void populate() {
                        double scroll = this.scrollAmount();
                        this.setFocused(null);
                        this.clearEntries();
                        if (page == PAGE_HUB) {
                                Button title = Button.builder(TITLE, b -> {}).build();
                                title.active = false;
                                addSidebarWidget(title);
                        } else {
                                addSidebarWidget(Button.builder(Component.literal("‹  " + pageName(page)),
                                                b -> openPage(parentPage())).build());
                        }
                        common.forEach(this::addSidebarWidget);
                        groups.forEach((name, controls) -> {
                                String key = page + "/" + name;
                                boolean open = expandedGroups.contains(key);
                                String label = (open ? "−  " : "+  ") + name + "  (" + controls.size() + ")";
                                addSidebarWidget(Button.builder(Component.literal(label), b -> {
                                        if (!expandedGroups.add(key)) expandedGroups.remove(key);
                                        // Wait for input dispatch to finish before changing the list.
                                        refreshRequested = true;
                                }).build());
                                if (open) controls.forEach(this::addSidebarWidget);
                        });
                        links.forEach(this::addSidebarWidget);
                        this.setScrollAmount(scroll);
                        this.syncSidebarWidgets();
                        refreshRequested = false;
                }

                void addSidebarWidget(AbstractWidget widget) {
                        this.addEntry(new SidebarWidgetEntry(widget));
                }

                void syncSidebarWidgets() {
                        for (OptionsList.AbstractEntry entry : this.children()) {
                                if (entry instanceof SidebarWidgetEntry sidebarEntry) {
                                        sidebarEntry.syncBounds();
                                }
                        }
                }

                @Override
                public int getRowWidth() {
                        return RTXSettingsScreen.this.sidebarPanelWidth();
                }

                @Override
                protected int scrollBarX() {
                        return this.getRight() - this.scrollbarWidth() - 2;
                }
        }

        /**
         * P0：把设置列表固定为左侧、纵向长列表，并同步刷新所有子控件位置与宽度。
         */
        private void applySidebarBounds() {
                if (this.list == null) {
                        return;
                }

                final int panelWidth = this.sidebarPanelWidth();
                final int top = 8;
                // 底部固定 32px 留给「确认」按钮，不随设置列表滚动隐藏。
                final int listHeight = Math.max(80, this.height - top - 40);

                this.list.updateSizeAndPosition(panelWidth, listHeight, 0, top);
                if (this.confirmButton != null) {
                        this.confirmButton.setWidth(this.sidebarWidgetWidth());
                        this.confirmButton.setPosition(SIDEBAR_PADDING_LEFT, this.height - 30);
                }
                if (this.list instanceof SidebarOptionsList sidebarList) {
                        sidebarList.syncSidebarWidgets();
                }
        }

        /**
         * P0：使用 SidebarOptionsList，彻底替代原版居中 310px 布局，
         * 让控件、命中框与滚动条全部跟随左侧 面板。
         */
        @Override
        protected void addContents() {
                this.list = new SidebarOptionsList();
                this.layout.addToContents(this.list);
                this.addOptions();
                this.confirmButton = this.addRenderableWidget(
                                Button.builder(Component.literal("确认按钮切换"), b -> this.confirmButtonChanges())
                                                .width(this.sidebarWidgetWidth())
                                                .build());
                this.updateConfirmButtonState();
        }

        @Override
        protected void addTitle() {
                // P0：标题统一放进左侧列表顶部，避免在右侧 预览区中央出现全屏标题。
        }

        @Override
        protected void init() {
                super.init();
                applySidebarBounds();
        }

        /**
         * P0：OptionsSubScreen.repositionElements() 会把 list 重新拉回整屏宽度，
         * 所以每次布局后再压回左侧 面板。
         */
        @Override
        protected void repositionElements() {
                super.repositionElements();
                this.applySidebarBounds();
        }

        /** 每帧刷新 HDR 状态行（读 C++ 原子位，零成本）。 */
        private void refreshHDRStatusLine() {
                if (this.hdrStatusLine == null) {
                        return;
                }

                final int status = NativeVulkan.isLoaded()
                                ? NativeVulkan.queryHDRStatusNative()
                                : -1;
                final String text;

                if (status < 0) {
                        text = "HDR 状态: 原生未加载";
                } else if ((status & 32) != 0) {
                        text = "HDR10 输出中（PQ）";
                } else if ((status & 16) == 0) {
                        text = "SDR（HDR 尚未生效）";
                } else if ((status & 8) == 0) {
                        text = "SDR（不支持 HDR10）";
                } else if ((status & 1) == 0) {
                        text = "SDR（无法读取系统 HDR）";
                } else if ((status & 2) == 0) {
                        text = "HDR 状态: 回退 SDR（显示器不支持 HDR）";
                } else if ((status & 4) == 0) {
                        text = "SDR（系统 HDR 未开启）";
                } else {
                        text = "HDR 状态: SDR（未知原因）";
                }

                this.hdrStatusLine.setMessage(Component.literal(text));
        }

        /**
         * 后处理 16 lane（顺序见 NativeVulkan.setPostProcessingParams 注释）。
         * 唯一构造点：applyPendingSettings 落盘与 tick() 实时预览共用，避免两处漂移。
         */
        private float[] buildPostDisplayParams() {
                return new float[] {
                                (float) this.postTonemapMode,
                                this.postExposureStrength,
                                this.postContrast,
                                this.postSaturation,
                                this.postGamma,
                                this.postBloomStrength,
                                this.postGainR, this.postGainG, this.postGainB,
                                this.postSharpenStrength,
                                this.colorManageKelvin, this.colorManageTint,
                                this.hdrReferenceWhiteNits, this.hdrPeakNits,
                                this.gamutCompress, this.postDitherScale };
        }

        /**
         * 2026-11-30：后处理页上半部分的实时预览。
         *
         * <p>
         * 原来这些滑条只改字段，必须点「应用」才下发；同一页的「精细分级」却是拖动即生效，
         * 于是上半页看起来像坏的（尤其右侧画面直通、世界不暂停时）。这里每帧比对一次
         * 字段快照，只有真的变了才调 native，开销是 16 次 float 比较。
         *
         * <p>
         * 只下发、不写存档：落盘仍由「应用」负责，保持"预览免费、保存显式"的分工。
         */
        private void syncPostDisplayLive() {
                if (!NativeVulkan.isLoaded()) {
                        return;
                }

                final float[] params = buildPostDisplayParams();
                // lane 0（色彩映射）来自切换按钮：未确认前实时预览只推已生效值，滑条 lane 照常实时预览。
                params[0] = (float) this.committedPostTonemapMode;
                boolean changed = !this.postLivePrimed;
                if (!changed) {
                        for (int i = 0; i < params.length; ++i) {
                                if (Float.compare(params[i], this.postLiveSentParams[i]) != 0) {
                                        changed = true;
                                        break;
                                }
                        }
                }
                if (changed) {
                        NativeVulkan.setPostProcessingParams(params);
                        if (this.postLiveSentParams == null
                                        || this.postLiveSentParams.length != params.length) {
                                this.postLiveSentParams = new float[params.length];
                        }
                        System.arraycopy(params, 0, this.postLiveSentParams, 0, params.length);
                }

                if (!this.postLivePrimed || this.committedPostContrastCurve != this.postLiveSentCurve) {
                        NativeVulkan.setPostContrastCurve(this.committedPostContrastCurve);
                        this.postLiveSentCurve = this.committedPostContrastCurve;
                }

                if (!this.postLivePrimed
                                || Float.compare(this.pendingAutoExposureCompensation,
                                                this.postLiveSentCompensation) != 0) {
                        // 自动曝光关闭时这个值只进 keyEV、没有消费者，下发本身无副作用。
                        NativeVulkan.setAutoExposureCompensationNative(
                                        this.pendingAutoExposureCompensation);
                        this.postLiveSentCompensation = this.pendingAutoExposureCompensation;
                }

                this.syncCameraFxLive();
                this.postLivePrimed = true;
        }

        private CycleButton<Boolean> camFxToggleButton(
                        String label,
                        boolean current,
                        java.util.function.Consumer<Boolean> setter) {
                return CycleButton.builder(
                                enabled -> Component.literal(enabled ? "开" : "关"),
                                current)
                                .withValues(false, true)
                                                .create(Component.literal(label), (button, enabled) -> {
                                        // 按钮切换类只暂存字段；底部「确认」统一提交并下发镜头特效。
                                        setter.accept(enabled);
                                });
        }

        private int buildCamFxMask() {
                int mask = 0;
                if (this.camFxDofEnabled) mask |= 1;
                if (this.camFxMotionBlurEnabled) mask |= 2;
                if (this.camFxAberrationEnabled) mask |= 4;
                if (this.camFxHeatHazeEnabled) mask |= 8;
                if (this.camFxWetLensEnabled) mask |= 16;
                if (this.camFxLensFlareEnabled) mask |= 32;
                if (this.camFxLensDirtEnabled) mask |= 64;
                if (this.camFxFilmGrainEnabled) mask |= 128;
                return mask;
        }

        private void syncCameraFxLive() {
                if (!NativeVulkan.isLoaded()) {
                        return;
                }
                final int mask = this.committedCamFxMask;
                if (!this.postLivePrimed || mask != this.postLiveSentCamFxMask) {
                        NativeVulkan.setCameraFxParams(
                                        (mask & 1) != 0 ? 1.0f : 0.0f,
                                        (mask & 2) != 0 ? 1.0f : 0.0f,
                                        (mask & 4) != 0 ? 1.0f : 0.0f,
                                        (mask & 8) != 0 ? 1.0f : 0.0f,
                                        (mask & 16) != 0 ? 1.0f : 0.0f,
                                        (mask & 32) != 0 ? 1.0f : 0.0f,
                                        (mask & 64) != 0 ? 1.0f : 0.0f,
                                        (mask & 128) != 0 ? 1.0f : 0.0f);
                        this.postLiveSentCamFxMask = mask;
                }
        }

        // ===== 2026-12-28 交互规则：滑条拖拽即生效；按钮切换类暂存、底部「确认」后生效 =====
        private Button confirmButton;
        private int pendingColorDiagnosticMode;
        private int committedPostTonemapMode;
        private int committedPostContrastCurve;
        private int committedCamFxMask;

        private long lastLiveApplyMillis;
        private long lastLiveInteractionMillis;
        private boolean liveDirty;

        private static final long LIVE_APPLY_INTERVAL_MS = 90L;
        private static final long LIVE_IDLE_MS = 1200L;

        /** 有未确认按钮改动的字段及其“已生效基线值”（标量为旧值，数组存基线数组配合按下标记录）。 */
        private final java.util.Map<Field, Object> stagedButtonBaselines = new java.util.LinkedHashMap<>();
        private final java.util.Map<Field, java.util.Set<Integer>> stagedButtonArrayIndices = new java.util.HashMap<>();
        private static List<Field> trackedValueFieldsCache;

        @Override
        public void tick() {
                super.tick();
                if (this.list instanceof SidebarOptionsList sidebar && sidebar.refreshRequested) {
                        sidebar.populate();
                }
                this.refreshHDRStatusLine();
                this.updateConfirmButtonState();
                this.syncPostDisplayLive();
                this.tickLiveApply();
        }

        private void refreshCommittedButtonCaches() {
                this.committedPostTonemapMode = this.postTonemapMode;
                this.committedPostContrastCurve = this.postContrastCurve;
                this.committedCamFxMask = buildCamFxMask();
        }

        /** 只按滑条改动触发实时下发；点击按钮/折叠组/翻页不会再触发整屏提交。 */
        private void tickLiveApply() {
                final long now = System.currentTimeMillis();
                if (!this.liveDirty) {
                        return;
                }
                if (now - this.lastLiveApplyMillis < LIVE_APPLY_INTERVAL_MS) {
                        return;
                }
                final boolean idle = now - this.lastLiveInteractionMillis > LIVE_IDLE_MS;
                this.lastLiveApplyMillis = now;
                this.applySliderChangesNow(idle);
                if (idle) {
                        this.liveDirty = false;
                }
        }

        private void markSliderLiveInteraction() {
                this.liveDirty = true;
                this.lastLiveInteractionMillis = System.currentTimeMillis();
        }

        /** 滑条 applyValue 统一入口：执行字段写入，滑条接管的字段从按钮暂存集移除并立即实时下发。 */
        private void runSliderApply(Runnable applyAction) {
                final java.util.Map<Field, Object> before = this.captureTrackedFields();
                try {
                        applyAction.run();
                } finally {
                        final java.util.Map<Field, Object> after = this.captureTrackedFields();
                        for (Field f : trackedValueFields()) {
                                final Object b = before.get(f);
                                final Object a = after.get(f);
                                if (fieldValuesEqual(b, a)) {
                                        continue;
                                }
                                if (a instanceof float[] aa && b instanceof float[] ba) {
                                        this.unstageSliderTouchedIndices(f, changedFloatIndices(aa, ba));
                                } else if (a instanceof int[] aa && b instanceof int[] ba) {
                                        this.unstageSliderTouchedIndices(f, changedIntIndices(aa, ba));
                                } else {
                                        this.stagedButtonBaselines.remove(f);
                                }
                        }
                        this.markSliderLiveInteraction();
                        this.updateConfirmButtonState();
                }
        }

        private void unstageSliderTouchedIndices(Field f, java.util.Set<Integer> changedIndices) {
                if (changedIndices.isEmpty()) {
                        return;
                }
                final java.util.Set<Integer> staged = this.stagedButtonArrayIndices.get(f);
                if (staged != null) {
                        staged.removeAll(changedIndices);
                        if (staged.isEmpty()) {
                                this.stagedButtonArrayIndices.remove(f);
                                this.stagedButtonBaselines.remove(f);
                        }
                } else if (!f.getType().isArray()) {
                        this.stagedButtonBaselines.remove(f);
                }
        }

        /** 只把滑条最新值提交到 Config/native（按钮暂存字段临时还原为已生效基线值，提交后恢复界面暂存值）。 */
        private void applySliderChangesNow(boolean flushToDisk) {
                if (this.stagedButtonBaselines.isEmpty()) {
                        this.applyPendingSettingsSafe(flushToDisk);
                        return;
                }
                final java.util.Map<Field, Object> savedUiValues = new java.util.HashMap<>();
                final List<Field> touched = new ArrayList<>();
                for (java.util.Map.Entry<Field, Object> entry : this.stagedButtonBaselines.entrySet()) {
                        final Field f = entry.getKey();
                        savedUiValues.put(f, this.readTrackedField(f));
                        touched.add(f);
                        this.writeTrackedField(f, this.fieldValueWithBaseline(f, entry.getValue()));
                }
                try {
                        this.applyPendingSettingsSafe(flushToDisk);
                } finally {
                        for (Field f : touched) {
                                this.writeTrackedField(f, savedUiValues.get(f));
                        }
                }
        }

        /** 底部「确认」按钮：一次性提交所有暂存的按钮切换并落盘。 */
        private void confirmButtonChanges() {
                this.liveDirty = false;
                final Field skyPresetField = findFieldByName("pendingSkyWeatherPreset");
                if (skyPresetField != null && this.stagedButtonBaselines.containsKey(skyPresetField)) {
                        this.applySelectedSkyPresetNow();
                }
                this.applyPendingSettingsSafe(true);
                RTXSettingsConfig.flush();
                this.clearStagedButtonState();
                this.refreshCommittedButtonCaches();
                this.postLivePrimed = false;
                this.syncPostDisplayLive();
                this.updateConfirmButtonState();
                this.scheduleRebuild();
        }

        private void clearStagedButtonState() {
                this.stagedButtonBaselines.clear();
                this.stagedButtonArrayIndices.clear();
        }

        private void updateConfirmButtonState() {
                if (this.confirmButton == null) {
                        return;
                }
                final int count = this.stagedButtonBaselines.size();
                if (count > 0) {
                        this.confirmButton.setMessage(Component.literal("确认按钮切换（" + count + " 项待生效）"));
                        this.confirmButton.active = true;
                } else {
                        this.confirmButton.setMessage(Component.literal("确认按钮切换（无待生效项）"));
                        this.confirmButton.active = false;
                }
        }

        private static Field findFieldByName(String name) {
                for (Field f : trackedValueFields()) {
                        if (f.getName().equals(name)) {
                                return f;
                        }
                }
                return null;
        }

        private static List<Field> trackedValueFields() {
                final List<Field> cached = trackedValueFieldsCache;
                if (cached != null) {
                        return cached;
                }
                final List<Field> fields = new ArrayList<>();
                for (Field f : RTXSettingsScreen.class.getDeclaredFields()) {
                        final int mod = f.getModifiers();
                        final Class<?> type = f.getType();
                        final String name = f.getName();
                        if (Modifier.isStatic(mod) || Modifier.isTransient(mod)) {
                                continue;
                        }
                        if (name.equals("page") || name.equals("section") || name.equals("lastYunjing")
                                        || name.equals("liveDirty") || name.equals("postLivePrimed")
                                        || name.startsWith("postLiveSent")) {
                                continue;
                        }
                        final boolean supported = type == int.class || type == float.class || type == boolean.class
                                        || type == long.class || type == double.class || type == float[].class
                                        || type == int[].class || Enum.class.isAssignableFrom(type);
                        if (!supported || (Modifier.isFinal(mod) && type != float[].class && type != int[].class)) {
                                continue;
                        }
                        try {
                                f.setAccessible(true);
                                fields.add(f);
                        } catch (RuntimeException ignored) {
                                // 跳过无法访问的字段
                        }
                }
                trackedValueFieldsCache = List.copyOf(fields);
                return trackedValueFieldsCache;
        }

        private java.util.Map<Field, Object> captureTrackedFields() {
                final java.util.Map<Field, Object> map = new java.util.HashMap<>();
                for (Field f : trackedValueFields()) {
                        map.put(f, this.readTrackedField(f));
                }
                return map;
        }

        private Object readTrackedField(Field f) {
                try {
                        final Object v = f.get(this);
                        if (v instanceof float[] arr) {
                                return arr.clone();
                        }
                        if (v instanceof int[] arr) {
                                return arr.clone();
                        }
                        return v;
                } catch (IllegalAccessException ex) {
                        return null;
                }
        }

        @SuppressWarnings({"unchecked", "rawtypes"})
        private void writeTrackedField(Field f, Object value) {
                if (value == null) {
                        return;
                }
                try {
                        if (value instanceof float[] fa) {
                                final Object cur = f.get(this);
                                if (cur instanceof float[] curArr) {
                                        System.arraycopy(fa, 0, curArr, 0, Math.min(fa.length, curArr.length));
                                        return;
                                }
                        }
                        if (value instanceof int[] ia) {
                                final Object cur = f.get(this);
                                if (cur instanceof int[] curArr) {
                                        System.arraycopy(ia, 0, curArr, 0, Math.min(ia.length, curArr.length));
                                        return;
                                }
                        }
                        if (!Modifier.isFinal(f.getModifiers())) {
                                f.set(this, value);
                        }
                } catch (IllegalAccessException ignored) {
                        // 忽略写入失败，不阻断界面交互
                }
        }

        private static boolean fieldValuesEqual(Object a, Object b) {
                if (a instanceof float[] fa && b instanceof float[] fb) {
                        return java.util.Arrays.equals(fa, fb);
                }
                if (a instanceof int[] ia && b instanceof int[] ib) {
                        return java.util.Arrays.equals(ia, ib);
                }
                return java.util.Objects.equals(a, b);
        }

        private static java.util.Set<Integer> changedFloatIndices(float[] a, float[] b) {
                final java.util.Set<Integer> out = new java.util.HashSet<>();
                final int n = Math.min(a.length, b.length);
                for (int i = 0; i < n; ++i) {
                        if (Float.compare(a[i], b[i]) != 0) {
                                out.add(i);
                        }
                }
                return out;
        }

        private static java.util.Set<Integer> changedIntIndices(int[] a, int[] b) {
                final java.util.Set<Integer> out = new java.util.HashSet<>();
                final int n = Math.min(a.length, b.length);
                for (int i = 0; i < n; ++i) {
                        if (a[i] != b[i]) {
                                out.add(i);
                        }
                }
                return out;
        }

        private void recordButtonFieldDiff(java.util.Map<Field, Object> before) {
                final java.util.Map<Field, Object> after = this.captureTrackedFields();
                for (Field f : trackedValueFields()) {
                        final Object b = before.get(f);
                        final Object a = after.get(f);
                        if (fieldValuesEqual(b, a)) {
                                continue;
                        }
                        if (a instanceof float[] aa && b instanceof float[] ba) {
                                this.stagedButtonBaselines.putIfAbsent(f, b);
                                final java.util.Set<Integer> idxs = this.stagedButtonArrayIndices
                                                .computeIfAbsent(f, k -> new java.util.HashSet<>());
                                idxs.addAll(changedFloatIndices(aa, ba));
                        } else if (a instanceof int[] aa && b instanceof int[] ba) {
                                this.stagedButtonBaselines.putIfAbsent(f, b);
                                final java.util.Set<Integer> idxs = this.stagedButtonArrayIndices
                                                .computeIfAbsent(f, k -> new java.util.HashSet<>());
                                idxs.addAll(changedIntIndices(aa, ba));
                        } else {
                                this.stagedButtonBaselines.putIfAbsent(f, b);
                        }
                }
                this.pruneRevertedStagedFields();
        }

        /** 用户把按钮又切回原值时，自动从暂存集移除，「确认」按钮随之回到无待生效状态。 */
        private void pruneRevertedStagedFields() {
                final var it = this.stagedButtonBaselines.entrySet().iterator();
                while (it.hasNext()) {
                        final var entry = it.next();
                        final Field f = entry.getKey();
                        final Object base = entry.getValue();
                        final Object cur = this.readTrackedField(f);
                        if (base instanceof float[] baseArr && cur instanceof float[] curArr) {
                                final java.util.Set<Integer> idxs = this.stagedButtonArrayIndices.get(f);
                                if (idxs == null) {
                                        it.remove();
                                        continue;
                                }
                                idxs.removeIf(i -> i < 0 || i >= curArr.length || i >= baseArr.length
                                                || Float.compare(curArr[i], baseArr[i]) == 0);
                                if (idxs.isEmpty()) {
                                        it.remove();
                                }
                        } else if (base instanceof int[] baseArr && cur instanceof int[] curArr) {
                                final java.util.Set<Integer> idxs = this.stagedButtonArrayIndices.get(f);
                                if (idxs == null) {
                                        it.remove();
                                        continue;
                                }
                                idxs.removeIf(i -> i < 0 || i >= curArr.length || i >= baseArr.length
                                                || curArr[i] == baseArr[i]);
                                if (idxs.isEmpty()) {
                                        it.remove();
                                }
                        } else if (fieldValuesEqual(cur, base)) {
                                it.remove();
                        }
                }
        }

        private Object fieldValueWithBaseline(Field f, Object baseline) {
                final Object cur = this.readTrackedField(f);
                if (baseline instanceof float[] baseArr && cur instanceof float[] curArr) {
                        final float[] merged = curArr.clone();
                        final java.util.Set<Integer> idxs = this.stagedButtonArrayIndices.get(f);
                        if (idxs != null) {
                                for (Integer idx : idxs) {
                                        if (idx != null && idx >= 0 && idx < merged.length && idx < baseArr.length) {
                                                merged[idx] = baseArr[idx];
                                        }
                                }
                        }
                        return merged;
                }
                if (baseline instanceof int[] baseArr && cur instanceof int[] curArr) {
                        final int[] merged = curArr.clone();
                        final java.util.Set<Integer> idxs = this.stagedButtonArrayIndices.get(f);
                        if (idxs != null) {
                                for (Integer idx : idxs) {
                                        if (idx != null && idx >= 0 && idx < merged.length && idx < baseArr.length) {
                                                merged[idx] = baseArr[idx];
                                        }
                                }
                        }
                        return merged;
                }
                return baseline;
        }

        /** 找鼠标位置下的切换按钮（OptionsList 的焦点挂在条目上，不能只看 Screen.getFocused()）。 */
        private CycleButton<?> cycleButtonAt(double mouseX, double mouseY) {
                if (!(this.list instanceof SidebarOptionsList sidebar)) {
                        return null;
                }
                final int top = this.list.getY();
                final int bottom = top + this.list.getHeight();
                if (mouseY < top || mouseY >= bottom) {
                        return null;
                }
                for (GuiEventListener entry : sidebar.children()) {
                        for (GuiEventListener child : ((net.minecraft.client.gui.components.events.ContainerEventHandler) entry).children()) {
                                if (child instanceof CycleButton<?> cb && cb.visible && cb.active
                                                && mouseX >= cb.getX() && mouseX < cb.getRight()
                                                && mouseY >= cb.getY() && mouseY < cb.getBottom()) {
                                        return cb;
                                }
                        }
                }
                return null;
        }

        /** 键盘操作时沿容器焦点找到最里层控件。 */
        private GuiEventListener focusedLeafWidget() {
                GuiEventListener focused = this.getFocused();
                while (focused instanceof net.minecraft.client.gui.components.events.ContainerEventHandler ceh
                                && ceh.getFocused() != null && ceh.getFocused() != focused) {
                        focused = ceh.getFocused();
                }
                return focused;
        }

        @Override
        public boolean mouseClicked(MouseButtonEvent event, boolean doubleClick) {
                final boolean onCycleButton = this.cycleButtonAt(event.x(), event.y()) != null;
                final java.util.Map<Field, Object> before = onCycleButton ? this.captureTrackedFields() : null;
                final boolean handled = super.mouseClicked(event, doubleClick);
                if (before != null) {
                        this.recordButtonFieldDiff(before);
                        this.updateConfirmButtonState();
                }
                return handled;
        }

        @Override
        public boolean mouseReleased(MouseButtonEvent event) {
                final boolean handled = super.mouseReleased(event);
                if (this.liveDirty) {
                        // 松开滑条立即做最终下发并落盘，不留在内存里等空闲。
                        this.liveDirty = false;
                        this.applySliderChangesNow(true);
                }
                return handled;
        }

        @Override
        public boolean mouseScrolled(double mouseX, double mouseY, double scrollX, double scrollY) {
                return super.mouseScrolled(mouseX, mouseY, scrollX, scrollY);
        }

        @Override
        public boolean keyPressed(KeyEvent event) {
                final boolean onCycleButton = this.focusedLeafWidget() instanceof CycleButton<?>;
                final java.util.Map<Field, Object> before = onCycleButton ? this.captureTrackedFields() : null;
                final boolean handled = super.keyPressed(event);
                if (before != null) {
                        this.recordButtonFieldDiff(before);
                        this.updateConfirmButtonState();
                }
                return handled;
        }

        @Override
        public void onClose() {
                // 滑条保持拖拽时已生效的结果并落盘；未按「确认」的按钮切换不提交，随关闭放弃。
                this.liveDirty = false;
                this.applySliderChangesNow(true);
                super.onClose();
        }

        /** P0：右侧 画面保持直通，不暂停世界。 */
        @Override
        public boolean isPauseScreen() {
                return false;
        }

        /** P0：只给左侧 设置面板画半透明底，右侧完全透出游戏画面。 */
        @Override
        public void extractBackground(GuiGraphicsExtractor guiGraphics, int mouseX, int mouseY, float partialTick) {
                final int panelWidth = this.sidebarPanelWidth();
                guiGraphics.fill(0, 0, panelWidth, this.height, 0xCC000000);
                guiGraphics.fill(panelWidth, 0, panelWidth + 1, this.height, 0x66FFFFFF);
        }

        private void group(String name) {
                if (this.section == this.page) this.activeGroup = name;
        }

        private void addOptionRow(AbstractWidget widget) {
                if (this.section != this.page) return;
                SidebarOptionsList sidebar = (SidebarOptionsList) this.list;
                if (this.activeGroup.isEmpty()) sidebar.common.add(widget);
                else sidebar.groups.computeIfAbsent(this.activeGroup, key -> new ArrayList<>()).add(widget);
        }

        private void addPageLink(int target) {
                if (this.section != this.page) return;
                SidebarOptionsList sidebar = (SidebarOptionsList) this.list;
                sidebar.links.add(Button.builder(Component.literal(pageName(target) + "  ›"),
                                b -> openPage(target)).build());
        }

        private AbstractSliderButton cloudSlider(
                        String label,
                        double minimum,
                        double maximum,
                        double increment,
                        float current,
                        String format,
                        DoubleConsumer setter) {
                return cloudSliderWithZero(
                                label, minimum, maximum, increment, current, format, null, setter);
        }

        // 2026-11-21 精简批（顾问 §3.2 0 值契约）：最左 0 槽不显示裸数字，
        // 改停靠语义文字（自动 / 关 / 跟随质量档）。仅改显示，存档与下发不变。
        private AbstractSliderButton cloudSliderWithZero(
                        String label,
                        double minimum,
                        double maximum,
                        double increment,
                        float current,
                        String format,
                        String zeroText,
                        DoubleConsumer setter) {
                return new AbstractSliderButton(
                                0,
                                0,
                                310,
                                20,
                                Component.empty(),
                                Math.clamp((current - minimum) / (maximum - minimum), 0.0, 1.0)) {
                        {
                                this.updateMessage();
                        }

                        private double snapped() {
                                return Math.clamp(
                                                Math.round((minimum + this.value * (maximum - minimum)) / increment) * increment,
                                                minimum, maximum);
                        }

                        @Override
                        protected void updateMessage() {
                                final double shown = this.snapped();
                                this.setMessage(Component.literal(label + ": " + (shown < 0.0 && !format.startsWith("%+")
                                                ? "内置默认"
                                                : zeroText != null && shown <= 0.0
                                                                ? zeroText
                                                                : String.format(
                                                                                java.util.Locale.ROOT, format,
                                                                                shown))));
                        }

                        @Override
                        protected void applyValue() {
                                RTXSettingsScreen.this.runSliderApply(() -> {
                                double value = Math.clamp(this.snapped(), minimum, maximum);
                                this.value = (value - minimum) / (maximum - minimum);
                                setter.accept(value);
                                this.updateMessage();
                                });
                        }
                };
        }

        private void addFooterButtons() {
                SidebarOptionsList sidebar = (SidebarOptionsList) this.list;
                if (this.page == PAGE_HUB) {
                        sidebar.links.add(Button.builder(Component.literal("全部恢复默认"),
                                        b -> resetAllRtxToDefaults()).build());
                        sidebar.links.add(Button.builder(Component.literal("完成"), b -> onClose()).build());
                } else {
                        sidebar.links.add(Button.builder(Component.literal("恢复本页默认"),
                                        b -> resetCurrentPageToDefaults()).build());
                        sidebar.links.add(Button.builder(Component.literal("返回上一级"),
                                        b -> openPage(parentPage())).build());
                }
                sidebar.populate();
        }

        /** P0：界面底部不再使用原版整屏 footer。 */
        @Override
        protected void addFooter() {
        }

        private int parentPage() {
                // P1：高级页返回其原页面；普通子页返回总页。
                final int base = advancedPageBase(this.page);
                return base >= 0 ? base : PAGE_HUB;
        }

        private void openPage(int target) {
                // 翻页只落盘已实时生效的滑条值；未确认的按钮切换保留在暂存区，按「确认」才生效。
                this.liveDirty = false;
                this.applySliderChangesNow(true);
                this.pageScroll.put(this.page, this.list.scrollAmount());
                this.page = target;
                this.minecraft.execute(this::rebuildPage);
        }

        private void rebuildPage() {
                double scroll = this.pageScroll.getOrDefault(this.page, 0.0);
                this.layout.removeChildren();
                this.rebuildWidgets();
                this.applySidebarBounds();
                this.list.setScrollAmount(scroll);
                if (this.list instanceof SidebarOptionsList sidebar) sidebar.syncSidebarWidgets();
        }

        /**
         * P0：当前子页面恢复默认。
         *
         * <p>先让配置层回到内置默认，再构造一个“全默认屏幕”只拷回当前页的字段；
         * 其他页的 pending 保持原值，随后 applyPendingSettings 会把它们写回配置，
         * 因此最终只有当前页落到默认值。</p>
         */
        private void resetCurrentPageToDefaults() {
                final int targetPage = this.page;
                if (targetPage == PAGE_ADV_COLOR_GRADE) {
                        this.applyColorGradePreset(PRESET_NEUTRAL);
                        RTXSettingsConfig.flush();
                        return;
                }
                if (targetPage == PAGE_POST) {
                        // 色彩分级是独立 record（不在 pending 字段里），后处理页重置时一并回中性。
                        this.applyColorGradePreset(PRESET_NEUTRAL);
                }
                // Color grading is edited directly, outside the pending fields.
                var grade = RTXSettingsConfig.getColorGradeSettings();
                if (!RTXSettingsConfig.resetAllToDefaults()) {
                        System.err.println("[RTX CONFIG] 恢复本页默认失败：配置层未重置");
                        return;
                }
                final RTXSettingsScreen defaults = new RTXSettingsScreen(this.parentScreen, this.options);
                this.copyPageDefaults(defaults, targetPage);
                if (targetPage != PAGE_POST) RTXSettingsConfig.setColorGradeSettings(grade);
                this.applyPendingSettingsSafe();
                RTXSettingsConfig.flush();
                this.liveDirty = false;
                this.clearStagedButtonState();
                this.refreshCommittedButtonCaches();
                this.postLivePrimed = false;
                this.updateConfirmButtonState();
                this.scheduleRebuild();
        }

        /** P0：全部 RTX 设置恢复出厂默认，回到总页。 */
        private void resetAllRtxToDefaults() {
                if (!RTXSettingsConfig.resetAllToDefaults()) {
                        System.err.println("[RTX CONFIG] 全部恢复默认失败：配置层未重置");
                        return;
                }
                final RTXSettingsScreen fresh = new RTXSettingsScreen(this.parentScreen, this.options);
                fresh.page = PAGE_HUB;
                fresh.section = PAGE_HUB;
                fresh.applyPendingSettingsSafe();
                RTXSettingsConfig.flush();
                this.minecraft.gui.setScreen(fresh);
        }

        private void copyPageDefaults(RTXSettingsScreen defaults, int targetPage) {
                if (targetPage == PAGE_CLOUD) beforeCloudLayout = null;
                for (Field field : RTXSettingsScreen.class.getDeclaredFields()) {
                        final int modifiers = field.getModifiers();
                        final String name = field.getName();
                        if (!isSettingField(name) || !belongsToPage(name, targetPage)) {
                                continue;
                        }
                        // pendingUeCloud 是 final 数组，不能整体替换，按内容拷贝。
                        if (name.equals("pendingUeCloud")) {
                                if (targetPage == PAGE_CLOUD) {
                                        try {
                                                field.setAccessible(true);
                                                final float[] source = (float[]) field.get(defaults);
                                                final float[] target = (float[]) field.get(this);
                                                if (source != null && target != null) {
                                                        System.arraycopy(
                                                                        source, 0, target, 0,
                                                                        Math.min(source.length, target.length));
                                                }
                                        } catch (Throwable ignored) {
                                        }
                                }
                                continue;
                        }
                        if (Modifier.isStatic(modifiers) || Modifier.isFinal(modifiers) || field.isSynthetic()) {
                                continue;
                        }
                        try {
                                field.setAccessible(true);
                                field.set(this, field.get(defaults));
                        } catch (Throwable ignored) {
                                // 单个字段拷贝失败不影响其它项
                        }
                }
        }

        private static boolean isSettingField(String name) {
                if (name.equals("postLivePrimed") || name.startsWith("postLiveSent")) {
                        return false;
                }
                if (name.endsWith("Index") || name.endsWith("Expanded")) {
                        return false;
                }
                return name.startsWith("pending")
                                || name.startsWith("post")
                                || name.startsWith("colorManage")
                                || name.startsWith("camFx")
                                || name.startsWith("ms")
                                || name.startsWith("phi")
                                || name.startsWith("shape")
                                || name.startsWith("amb")
                                || name.startsWith("cloud")
                                || name.startsWith("fogExtras")
                                || name.startsWith("groundAerial")
                                || name.startsWith("wp")
                                || name.startsWith("water")
                                || name.startsWith("wind")
                                || name.equals("moonStrength")
                                || name.equals("moonPhase")
                                || name.startsWith("profile")
                                || name.startsWith("wispy");
        }

        private static boolean belongsToPage(String name, int page) {
                switch (page) {
                        case PAGE_UPSCALER:
                                return name.startsWith("pendingReflex")
                                                || name.startsWith("pendingRR")
                                                || name.startsWith("pendingCustomUpscale")
                                                || name.startsWith("pendingDenoiser")
                                                || name.startsWith("pendingGi")
                                                || name.startsWith("pendingAo")
                                                || name.startsWith("pendingVolumetricRestir")
                                                || name.startsWith("pendingSunShadow")
                                                || name.startsWith("pendingLocalLightRis")
                                                || name.startsWith("pendingLocalLightArea")
                                                || name.startsWith("pendingWaterReflection")
                                                || name.startsWith("pendingGlossy")
                                                || name.startsWith("pendingDynamicRtas")
                                                || name.startsWith("pendingMaxRtParticles")
                                                || name.startsWith("pendingRtSpp")
                                                || name.startsWith("pendingBuiltinLod")
                                                || name.startsWith("pendingSspt")
                                                || name.startsWith("pendingSsr")
                                                || name.startsWith("pendingRtGlossy")
                                                || name.startsWith("pendingGiNear")
                                                || name.startsWith("pendingSLDev")
                                                || name.startsWith("pendingMotion")
                                                || name.startsWith("pendingSer")
                                                || name.startsWith("pendingFG")
                                                || name.equals("pendingDirectLightMode")
                                                || name.equals("pendingIndirectMode")
                                                || name.equals("pendingSparseRatePercent")
                                                || name.equals("postTlasCullDistance")
                                                || name.equals("postTlasFrustumCullMargin")
                                                || name.equals("postRrFarCloudDistance");
                        case PAGE_SKY:
                                return (name.startsWith("pendingSun")
                                                && !name.equals("pendingSunShadowSamples"))
                                                || name.startsWith("pendingAtmo")
                                                || name.startsWith("pendingStar")
                                                || name.startsWith("pendingGalaxy")
                                                || name.startsWith("pendingAurora")
                                                || name.startsWith("pendingMoon")
                                                || name.startsWith("pendingRainSkyDim")
                                                || name.startsWith("wind")
                                                || name.equals("moonStrength")
                                                || name.equals("moonPhase");
                        case PAGE_CIRRUS:
                                return name.startsWith("pendingCirrus");
                        case PAGE_CLOUD:
                                return name.startsWith("pendingCloud")
                                                || name.equals("pendingYunjing")
                                                || name.startsWith("pendingDynamic")
                                                || name.startsWith("pendingPowder")
                                                || name.equals("pendingUeCloud")
                                                || name.startsWith("ms")
                                                || name.startsWith("phi")
                                                || name.startsWith("shape")
                                                || name.startsWith("amb")
                                                || name.startsWith("cloud")
                                                || name.startsWith("groundAerial")
                                                || name.startsWith("profile")
                                                || name.startsWith("wispy");
                        case PAGE_FOG:
                                return (name.startsWith("pendingFog"))
                                                || (name.startsWith("pendingRain")
                                                                && !name.equals("pendingRainSkyDimScale"))
                                                || name.startsWith("pendingSnow")
                                                || name.startsWith("pendingRainWall")
                                                || name.startsWith("pendingGodRay")
                                                || name.startsWith("pendingUdw") || name.startsWith("pendingSkyWeather")
                                                || name.equals("pendingPuddleRippleStrength")
                                                || name.startsWith("fogExtras");
                        case PAGE_WATER:
                                return name.startsWith("waterWave") || name.startsWith("waterFft")
                                                || (name.startsWith("pendingWater")
                                                                && !name.equals("pendingWaterReflectionInterval"))
                                                || name.startsWith("pendingTrueSubsurface")
                                                || (name.startsWith("pendingLocalLight")
                                                                && !name.endsWith("RisCandidates")
                                                                && !name.endsWith("AreaSamples"))
                                                || name.startsWith("pendingDynamicLight")
                                                || name.equals("pendingNoDirectLightAmbient")
                                                || name.equals("postMirrorBounceCount")
                                                || name.startsWith("pendingMaterial")
                                                || name.startsWith("pendingPOM")
                                                || name.equals("pendingArmorMetal")
                                                || name.startsWith("wp")
                                                || name.startsWith("water");
                        case PAGE_POST:
                                boolean postCull = name.equals("postTlasCullDistance")
                                                || name.equals("postTlasFrustumCullMargin")
                                                || name.equals("postRrFarCloudDistance");
                                return ((name.startsWith("post") && !name.startsWith("postLive") && !postCull && !name.equals("postMirrorBounceCount")))
                                                || name.startsWith("pendingHDR")
                                                || name.startsWith("pendingAutoExposure")
                                                || name.startsWith("camFx")
                                                || name.startsWith("colorManage");
                        case PAGE_ADV_UPSCALER:
                                return name.startsWith("pendingFGFrameSync")
                                                || name.startsWith("pendingFGRefreshCap")
                                                || name.startsWith("pendingMotionVectors")
                                                || name.startsWith("pendingAo")
                                                || name.startsWith("pendingVolumetricRestir")
                                                || name.startsWith("pendingSunShadow")
                                                || name.startsWith("pendingLocalLightRis")
                                                || name.startsWith("pendingLocalLightArea")
                                                || name.startsWith("pendingWaterReflection")
                                                || name.startsWith("pendingGlossy")
                                                || name.startsWith("pendingDynamicRtas")
                                                || name.startsWith("pendingMaxRtParticles")

                                                || name.startsWith("pendingGiNearRate")
                                                || name.equals("pendingGlossyRoughLod")
                                                || name.equals("postTlasCullDistance")
                                                || name.equals("postTlasFrustumCullMargin")
                                                || name.equals("postRrFarCloudDistance");
                        case PAGE_ADV_GATES:
                                return name.equals("pendingSerEnabled")
                                                || name.equals("pendingSLDevPlugins")
                                                || name.equals("pendingGiRoulette")
                                                || name.equals("pendingPathGuiding")
                                                || name.equals("pendingDirectLightMode")
                                                || name.equals("pendingIndirectMode")
                                                || name.equals("pendingSparseRatePercent")
                                                || name.equals("pendingMotionDebugView");
                        case PAGE_ADV_SKY:
                                return name.equals("pendingAtmoRayleighScale")
                                                || name.equals("pendingAtmoMultiScatterScale")
                                                || name.equals("pendingAtmoNightAirglowScale")
                                                || name.equals("pendingRainSkyDimScale")
                                                || name.equals("groundAerialOcclusion")
                                                || name.equals("pendingMoonLightFloor")
                                                || name.equals("pendingMoonDaylightDim")
                                                || name.equals("pendingAuroraFlowSpeed")
                                                || name.equals("moonStrength")
                                                || name.equals("moonPhase");
                        case PAGE_ADV_CLOUD:
                                return name.equals("pendingCloudTurbulenceBoil")
                                                || name.equals("pendingCloudLightningStrength")
                                                || name.equals("pendingCloudViewDistance")
                                                || name.equals("pendingCloudDriftSpeedMul")
                                                || name.equals("pendingCloudConvectionSpeed");
                        case PAGE_ADV_FOG:
                                return name.equals("pendingFogHeight")
                                                || name.equals("pendingFogScaleHeight")
                                                || name.equals("pendingFogAmbientStrength")
                                                || name.equals("pendingFogAnisotropy")
                                                || name.equals("pendingFogStartDistance")
                                                || name.equals("pendingFogCurlStrength")
                                                || name.equals("pendingFogTintR")
                                                || name.equals("pendingFogTintG")
                                                || name.equals("pendingFogTintB")
                                                || name.equals("pendingRainRippleSize")
                                                || name.equals("pendingRainWidth")
                                                || name.equals("pendingRainStreakLength")
                                                || name.equals("pendingRainOpacity")
                                                || name.equals("pendingRainDensityScale")
                                                || name.equals("pendingRainBrightness")
                                                || name.startsWith("pendingSnow")
                                                || name.startsWith("pendingRainWall");
                        case PAGE_ADV_WATER:
                                return name.equals("pendingWaterStyleCausticStrength")
                                                || name.startsWith("pendingDynamicLight")
                                                || name.equals("pendingPOMDepth")
                                                || name.equals("pendingPOMSharp")
                                                || name.equals("pendingLocalLightMaxDistance")
                                                || name.equals("pendingLocalLightIntensity")
                                                || name.equals("pendingLocalLightShapeShadow")
                                                || name.equals("pendingArmorMetal")
                                                || name.equals("postMirrorBounceCount")
                                                || name.equals("pendingTrueSubsurfaceScattering")
                                                || name.startsWith("wp")
                                                || name.startsWith("waterWave")
                                                || name.startsWith("waterSim")
                                                || name.startsWith("waterFft")
                                                || name.startsWith("waterSss");

                        default:
                                return false;
                }
        }

        private void addHubButtons() {
                addPageLink(PAGE_UPSCALER);
                addPageLink(PAGE_SKY);
                addPageLink(PAGE_CLOUD);
                addPageLink(PAGE_FOG);
                addPageLink(PAGE_WATER);
                addPageLink(PAGE_POST);
        }

        private static String pageName(int target) {
                return switch (target) {
                        case PAGE_UPSCALER -> "性能与超分";
                        case PAGE_SKY -> "天空与天体";
                        case PAGE_CLOUD -> "体积云";
                        case PAGE_FOG -> "天气与雾";
                        case PAGE_WATER -> "水面与材质";
                        case PAGE_POST -> "后处理";
                        case PAGE_ADV_UPSCALER -> "高级性能";
                        case PAGE_ADV_GATES -> "实验与调试";
                        case PAGE_ADV_SKY -> "大气与月光";
                        case PAGE_CIRRUS -> "高层卷云";
                        case PAGE_ADV_CLOUD -> "云层动态与细节";
                        case PAGE_ADV_FOG -> "雾与雨雪细节";
                        case PAGE_ADV_WATER -> "波浪、材质与照明";
                        case PAGE_ADV_COLOR_GRADE -> "调色预设与分级";
                        default -> "RTX 设置";
                };
        }

        /** P1：独立高级页对应的原页面；非高级页返回 -1。 */
        private static int advancedPageBase(int targetPage) {
                switch (targetPage) {
                        case PAGE_ADV_UPSCALER:
                        case PAGE_ADV_GATES:
                                return PAGE_UPSCALER;
                        case PAGE_ADV_SKY:

                                return PAGE_SKY;
                        case PAGE_CIRRUS:
                        case PAGE_ADV_CLOUD:
                                return PAGE_CLOUD;
                        case PAGE_ADV_FOG:
                                return PAGE_FOG;
                        case PAGE_ADV_WATER:
                                return PAGE_WATER;
                        case PAGE_ADV_COLOR_GRADE:
                                return PAGE_POST;
                        default:
                                return -1;
                }
        }

}
