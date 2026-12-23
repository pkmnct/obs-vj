// Repeat Grid: tiles the source gridWidth x gridHeight times.
// An obs-shaderfilter shader (load it with "Load shader text from file").
// The VJ Mixer's Grid effect uses it and sets gridWidth and gridHeight.
// Part of obs-vj, GPL-3.0.

uniform int gridWidth<
    string label = "Grid Width (tiles)";
    string widget_type = "slider";
    int minimum = 1;
    int maximum = 32;
    int step = 1;
> = 4;

uniform int gridHeight<
    string label = "Grid Height (tiles)";
    string widget_type = "slider";
    int minimum = 1;
    int maximum = 32;
    int step = 1;
> = 4;

float wrap1(float x)
{
    return x - floor(x);
}

float4 mainImage(VertData v_in) : TARGET
{
    // Scale the UVs by the tile counts, then wrap each into its own tile.
    float2 uv = v_in.uv * float2(float(gridWidth), float(gridHeight));
    uv = float2(wrap1(uv.x), wrap1(uv.y));
    return image.Sample(textureSampler, uv);
}
