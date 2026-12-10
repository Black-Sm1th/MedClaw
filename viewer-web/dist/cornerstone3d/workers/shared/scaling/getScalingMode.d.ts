import type { Types } from '@cornerstonejs/core';
export type ScalingMode = 'PT_SUV' | 'RTDOSE' | 'RESCALE' | 'NONE';
export declare function getScalingMode(scalingParameters: Types.ScalingParameters): ScalingMode;
export declare function hasNonIntegerScaling(scalingParameters: Types.ScalingParameters): boolean;
