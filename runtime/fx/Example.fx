// Minimal ReShade FX effect used by the Android compiler self-test.
// It is compiled, never rendered on the game image.

texture BackBufferTex : COLOR;
sampler BackBuffer
{
	Texture = BackBufferTex;
};

uniform float Amount <
	ui_type = "slider";
	ui_min = 0.0;
	ui_max = 1.0;
	ui_step = 0.01;
	ui_label = "Amount";
> = 0.5;

void VS(in uint id : SV_VertexID,
	out float4 position : SV_Position,
	out float2 texcoord : TEXCOORD0)
{
	texcoord = float2((id << 1) & 2, id & 2);
	position = float4(texcoord * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 PS(float2 texcoord : TEXCOORD0) : SV_Target
{
	float3 color = tex2D(BackBuffer, texcoord).rgb;
	float gray = dot(color, float3(0.299, 0.587, 0.114));
	return float4(lerp(color, gray.xxx, Amount), 1.0);
}

technique Example <
	ui_label = "Example";
>
{
	pass
	{
		VertexShader = VS;
		PixelShader = PS;
	}
}
