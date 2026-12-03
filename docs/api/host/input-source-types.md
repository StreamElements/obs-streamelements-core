# Input source types

`window.host`

The available-input methods below list registered types and their defaults
without creating sources. A listed type may still fail when actually
created, for example if a third-party plug-in is missing files. Use
`getInputSourceProperties` when you need properties for particular settings;
unlike the listing calls, it creates a source.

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

**Data structures:** [`InputSourceTypeInfo`](../types/InputSourceTypeInfo.md)
