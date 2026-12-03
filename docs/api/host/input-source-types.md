# Input source types

`window.host`

SE.Live creates temporary instances when listing source types because the
registered metadata is not sufficient for every plug-in. SVG Source is
skipped only when its required shader cannot be read from its installed
data directory. Reinstall the complete SVG Source package to use that type
again.

## `getAvailableInputSourceTypes(ResultCallback<InputSourceTypeInfo[]>)`

Available since API version 1.2

Get a list of available input source types.

An input source type may provide video and/or audio input.

Examples of input source types include the Browser Source, Video Capture Devices, and the Game Capture Source.

**Data structures:** [`InputSourceTypeInfo`](../types/InputSourceTypeInfo.md)

## `getAvailableVideoInputSourceTypes(ResultCallback<InputSourceTypeInfo[]>)`

Available since API version 6.0

Get a list of available video input source types.

An input source type may provide **video** input.

**Data structures:** [`InputSourceTypeInfo`](../types/InputSourceTypeInfo.md)

## `getAvailableAudioInputSourceTypes(ResultCallback<InputSourceTypeInfo[]>)`

Available since API version 6.0

Get a list of available audio input source types.

An input source type may provide **audio** input.

**Data structures:** [`InputSourceTypeInfo`](../types/InputSourceTypeInfo.md)

## `getInputSourceProperties(InputSourceTypeInfo, ResultCallback<InputSourceTypeInfo | null>)`

**Available since API version 6.0**

Get **input** source type’s properties.

This works by creating a source of *InputSourceTypeInfo.class* with *InputSourceTypeInfo.settings* applied to it, and returning an *InputSourceTypeInfo* with *InputSourceTypeInfo.properties* field adjusted to the source settings.

For an incomplete SVG Source installation, this returns `null`. No source
setting can bypass the shader load in SVG Source's constructor.

**Data structures:** [`InputSourceTypeInfo`](../types/InputSourceTypeInfo.md)
