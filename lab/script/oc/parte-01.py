#!/usr/bin/env python3
# oc.py: one question to a free model of opencode, for review_patch.py and write_probe.py.
# ask(prompt, models) -> (text, model), or (None, None) when no model answered.
# - The agent "sem-tools" of ~/.config/opencode/opencode.json (permission "*": deny), in an empty folder. On
#   2026-11-07 the default agent read ~/.config/opencode from the empty folder (the read tool), so a rule in the
#   prompt is no sandbox. With opencode 2.2.6 and `opencode reload` the custom agent loads (on 2026-10-30 it did not).
#   With no tools, the request is ~8k tokens smaller (11k to 2.4k for a short prompt), so groq's 8000 TPM fits.
#   SNX_OC_AGENT picks another agent.
# - An empty folder is the working folder: the agent must not read the repository or the lab.
# - Each call goes to oc-chamadas.tsv (date, time, model, seconds, result, step). ordena() puts last the models that
#   failed most of their recent calls.
# - "@name" in a prompt makes opencode look for a file of that name. On 2026-10-30 "@stub" of a .swipc file made it
#   search the disk, and the run hung. The full-width sign reads the same to the model.
# What a caller sends leaves the machine. Never put a game file in a prompt (keys, dumps, extracted files). Game log lines and disassembly go to the
# opencode models as they are (Fernando, 2026-11-04: the steps and the fallback need them). SNX_FILTRA_JOGO=1 removes
# them with sem_jogo().
import contextlib, fcntl, os, re, shutil, signal, subprocess, sys, tempfile, threading, time
try:
    import oc_andamento
except ImportError:   # a copy of oc.py alone (a test, a worktree): no progress log
    class oc_andamento:
        inicio = staticmethod(lambda *a: None)
        fim = staticmethod(lambda *a: None)

FREE = ["opencode/nemotron-3.5-lightning-free"]
# 2026-11-06: the other free models of opencode in "opencode models" that day. They share the free limit of opencode
FREE += ["opencode/big-pickle", "opencode/mimo-v2.6-flash-free", "opencode/nemotron-3.5-super-vl-free",
         "opencode/flint-40b-free", "opencode/iceman-free"]
# the free models of OpenRouter (an account of Fernando, 2026-10-30): when the opencode free limit is reached
# ("Free usage limit reached"), and level 3 of the generator ladder. About 50 requests a day with no credits
# 2026-11-06: each ":free" model in "opencode models" that day, best first (the ClawLabs ranking). inkling:free is gone.
# The two Gemma 4 models are last: that day both gave "Provider returned error", and the other 10 answered
OPENROUTER = ["openrouter/nvidia/nemotron-3-ultra-550b-a55b:free", "openrouter/nvidia/nemotron-3.5-super-vl:free",
              "openrouter/nvidia/nemotron-3.5-lightning:free", "openrouter/nvidia/nemotron-3-nano-omni-30b-a3b-reasoning:free",
              "openrouter/openrouter/free", "openrouter/google/gemma-4-26b-a4b-it:free",
              "openrouter/google/gemma-4-31b-it:free"]
# more free providers that Fernando added to opencode (2026-10-30). The test of that night ("(int32_t)(uint32_t)0xFFFFFFFF"):
# apinex and moonmath-zro answered. anyrouter, nvidia-build, tokenharbor, beatapi and the DeepSeek key gave no answer
APINEX = ["apinex/free/kimi-k3", "apinex/free/qwen-3.8-max", "apinex/free/gpt-6-luna", "apinex/free/glm-5.3",
          "apinex/free/deepseek-v4.1-flash", "apinex/free/minimax-m3.1-flash", "apinex/free/glm-5.3-flash",
          # 2026-11-05: 4 more free models of apinex, which answered after the daily check-in
          "apinex/free/gemini-3.8-flash", "apinex/free/hy4", "apinex/free/muse-spark-1.3", "apinex/free/mimo-v2.6-flash",
          "moonmath-zro/deepseek-v4.1-flash"]
# 2026-10-31: the ones of the next providers that answered (kilo-free, ovh-free, google). The others lacked a key or a
# free quota
MAIS = ["kilo-free/kilo-auto/free", "ovh-free/Qwen3.5-397B-A17B", "ovh-free/gpt-oss-120b",
        "kilo-free/nvidia/nemotron-3-ultra-550b-a55b:free"]
# 2026-11-05: the ones that answered a short probe that day (testar-provedores-opencode.py). The others had no key
# file, no free plan, no balance, or the model was gone
MAIS2 = ["groq/openai/gpt-oss-120b", "groq/qwen/qwen3.8-27b", "tokenharbor/deepseek-v4.1-flash:free",
         "tokenharbor/mimo-v2.6-flash:free", "beatapi/deepseek-v4.1-flash-free",
         "requesty-free/nvidia/nemotron-3-ultra-550b-a55b", "requesty-free/google/gemma-4-31b-it",
         "inception/mercury-3", "ovh-free/Qwen3.8-27B",
         "kilo-free/nvidia/nemotron-3.5-super-vl:free"]
# 2026-11-06: Pollinations with a key (enter.pollinations.ai, "Quest pollen only"). These 5 answered a short probe
POLLINATIONS = ["pollinations/moonshotai/kimi-k3", "pollinations/z-ai/glm-5.3", "pollinations/deepseek/deepseek-v4.1-flash",
                "pollinations/community/YoannDev90/nvidia-mistral-large-4-1t-a52b:free", "pollinations/openai/gpt-oss-20b"]
# 2026-11-07: AIHubMix (aihubmix.com), free models with no top-up. 5 RPM, 100 to 500 requests a day for each model.
# These 5 answered a short probe. kimi-for-coding-free refuses an account with no top-up
AIHUBMIX = ["aihubmix/coding-glm-5.3-free", "aihubmix/coding-kimi-k3-free", "aihubmix/coding-minimax-m3-free",
            "aihubmix/coding-glm-5.3-flash-free", "aihubmix/nemotron-3-ultra-550b-a55b-free"]
# 2026-11-07: ShareLLM (an unofficial relay), on its "Free" route. These 4 answered a short probe. Its free bonus is
# only $0.015 each 5 hours (about 300 short calls), so it comes last
SHARELLM = ["sharellm/kimi-k3", "sharellm/deepseek-v4.1-flash-1017", "sharellm/step-5", "sharellm/Ling-3.1-flash"]
# 2026-11-16: OrcaRouter (orcarouter.ai), a gateway with a few $0 models. The free models need a GitHub account linked
# in its profile. That day hy4-preview answered the C probe in about 20 s (about 900 reasoning tokens). The other free
# models (orcarouter/free, deepseek v4 and v4.1 flash, glm-5.3-flash, hy3) gave "Free model capacity is limited" 3 times
ORCAROUTER = ["orcarouter/tencent/hy4-preview-free"]
# 2026-11-17: AgentRouter (agentrouter.org, a community relay), through opencode only: the API refuses an unknown
# client. Claude and GPT come in daily batches (02:00 and 11:00 UTC), then "402 Budget pool quota has been exhausted".
# gpt-5.6-sol and gpt-6.1-sol answered the C probe. gpt-6.1-sol takes only the Responses API (the provider
# agentrouter-resp, @ai-sdk/openai). /api/pricing is the true list of names and groups: gpt-6-astra is only in the
# svip and test groups, and deepseek-v4-flash and glm-5.3 of its guide were not there that day
AGENTROUTER = []
# 2026-11-17: Coarena (coarena.ai), $1 a day and 10 requests a minute on the free plan, with only these 3 models. They
# answered the C probe. It keeps and licenses the prompts, so it gets only sem_jogo() (SEM_JOGO_SEMPRE), and comes late
COARENA = ["coarena/gpt-6-luna", "coarena/gemini-3-8-flash", "coarena/deepseek-v4-1-flash-1017"]
# 2026-11-19: Kafox (kafox.dev, a gateway in BRL), 5M free tokens a day for each account, 60 requests a minute. Its
# free models resell free tiers of OpenRouter, Groq and Cohere, with a quota of their own. Cloudflare refuses the
# Python-urllib User-Agent (error 1010). 15 of 23 answered the C probe over HTTP. Through opencode (agent sem-tools)
# these 6 answered "ok". gpt-oss-120b and qwen3.8-27b (Groq upstream) gave "temporariamente indisponivel" 5 times
# with the long prompt of opencode. kafox-free picks a free model and changes route by itself, so it comes last
KAFOX = ["kafox/nvidia/nemotron-3.5-super-vl-120b-a12b (free)", "kafox/deepseek-freemium (free)",
         "kafox/glm-4.5-flash (free)", "kafox/nvidia/nemotron-3.5-lightning-30b-a3b (free)",
         "kafox/openai/gpt-oss-20b (free)", "kafox/kafox-free"]
# 2026-11-19: the free providers of the GambiarraAPI list (gambiarraapi.cloud/apis) that answered the C probe that
# day, and then "ok" through opencode (agent sem-tools). BazaarLink: 5 ":free" models. NightRouter: only
# glm-5.3-flash-free (the others ask for a plan). UnoRouter: 154 ":free" models, but most give "consent_required"
# until Fernando agrees on unorouter.com/consents (he did, 2026-11-19), and qwen3.5-plus has 50 calls a day. Its free
# tier allows 1 to 5 calls a minute for each model (429 with Retry-After 60). These 4 answered
GAMBIARRA = ["bazaarlink/qwen/qwen3.7-flash:free", "bazaarlink/deepseek-v4-flash-0731free",
             "bazaarlink/stealth/glyph-cluster:free", "bazaarlink/nemotron-3.5-lightning-free",
             "bazaarlink/auto:free"]
# 2026-11-19: from the free-LLM catalogs (nejib1/Free-LLM, freellm.site and others). All answered the C probe and then
# "ok" through opencode. Regolo is a trial of 30 days from 2026-11-19 (1M tokens a day). IteraCompute gives Qwen3.8 27B
# free until 2026-11-24 00:00 PT. After those dates they refuse for balance, and the quota mark skips them.
# LLMTR has a daily allowance for each model; qwen3.8-27b-free and nemotron-3.5-super-vl-free said "Free models are
# busy" through opencode that day. MegaNova (wrong answers or "upgrade") and LLM.kiwi ("Pro or VIP key") are not here
CATALOGOS = ["llmtr/qwen/qwen3.8-27b-free",
             "llmtr/nvidia/nemotron-3.5-super-vl-free"]
# 2026-11-19: Cohere models only. xkiro gives 30M tokens after a Telegram check and 500k a day. The Cohere trial key
# has 1000 calls a month, so it comes after xkiro. ZhangYu, Vyce and bike4mind are not here: ZhangYu had no quota,
# Vyce asks for a Discord or Google check, and bike4mind has no /chat/completions route
# 2026-11-21 (Fernando): no direct cohere/ models. The trial key gave "upgrade to a Production key" at each call
COHERE = ["xkiro/cohere/command-a-plus", "xkiro/cohere/command-a", "xkiro/cohere/north-mini-code"]
# 2026-11-19: Vyce (vyceai.com, marked "super unstable" by GambiarraAPI), after a Discord or Google check. "wave" answered
# the C probe and "ok" through opencode. glm-5.3-flash, gpt-oss-120b and nemotron-3.5-super-vl gave 503 that day
VYCE = []
# 2026-11-21: from the awesome-freellm-apis list. Both answered a tool call over HTTP and "ok" through opencode (agent
# sem-tools). Agnes: only the flash models (the pro ones say "Insufficient user quota"), about 1 s each. Aion Labs has a
# daily token limit ("Daily token limit exceeded" on aion-3.5 once that day), and Cloudflare refuses the Python-urllib
# User-Agent (error 1010). AIMLAPI is not here: its 4 free models said "run out of funds"
AGNES_AION = ["agnes/agnes-3.0-flash", "agnes/agnes-2.5-flash", "aionlabs/aion-labs/aion-3.5",
              "aionlabs/aion-labs/aion-3.5-mini", "aionlabs/aion-labs/aion-3.0"]
# 2026-11-07: Vireonix, with no key (20M input and 200k output tokens each hour for each IP). It answered "Say hi",
# but gave a fast 502 ("temporarily unavailable") to the C probe 6 times that day. A 502 costs less than 1 s, so it is last
VIREONIX = ["vireonix/auto"]
# 2026-11-21: OpenCode Go (US$ 10 a month, Fernando subscribed that day). Monthly allowance for each model, with 20% in
# 5 h and 50% in a week: GLM-5.3 $500, DeepSeek V4.1 Flash $100, Kimi K3.1 Pro $15 (about 147 requests in 5 h). All 9
# answered "ok" through opencode (agent sem-tools), and 8 stay here. The DeepSeek models need the region Global in the console. Retention
# is 0 days for GLM, Kimi and DeepSeek. ordena() keeps these before all the free models (Fernando: Go first, then free)
GO = ["opencode-go/glm-5.3", "opencode-go/deepseek-v4.1-flash", "opencode-go/deepseek-v4-pro", "opencode-go/qwen4-max",
      "opencode-go/kimi-k3.1-pro", "opencode-go/minimax-m3", "opencode-go/gemini-4-argon",
      "opencode-go/glm-5.3-flash"]   # no claude-haiku-5-5: no Claude model at all (Fernando, 2026-11-21)
# apinex back in FREE (Fernando, 2026-12-05): he adds tokens when they run out. A spent balance pauses it for 24 h
# (_fim_da_marca), so the cascade skips it until then
# M1268 (2026-11-23): the 6 providers of opencode.json that oc.py never used, each model with the short test (only the
# word "ok"). cloudflare-workers-ai: 10 of 17 answered in 8 to 19 s (the Workers Free plan: 10000 neurons a day). The
# other 7 need a paid plan, a model agreement or another body. huggingface (91 models) gave HTTP 401, ollama-cloud-free
# "Unauthorized", gonka "Missing API key", cerebras "Wrong API Key" and nous "Payment required": their keys in
# opencode.json do not work today. Fernando changes the keys, then a new test can add them
CLOUDFLARE = ["cloudflare-workers-ai/@cf/ibm-granite/granite-4.0-h-micro",
              "cloudflare-workers-ai/@cf/google/gemma-4-26b-a4b-it",
              "cloudflare-workers-ai/@cf/meta/llama-3.3-70b-instruct-fp8-fast",
              "cloudflare-workers-ai/@cf/zai-org/glm-4.7-flash",
              "cloudflare-workers-ai/@cf/mistralai/mistral-small-3.1-24b-instruct",
              "cloudflare-workers-ai/@cf/meta/llama-4-scout-17b-16e-instruct",
              "cloudflare-workers-ai/@cf/openai/gpt-oss-120b",
              "cloudflare-workers-ai/@cf/qwen/qwen2.5-coder-32b-instruct",
              "cloudflare-workers-ai/@cf/openai/gpt-oss-20b",
              "cloudflare-workers-ai/@cf/qwen/qwen3.8-27b"]
# 2026-12-04: removed 29 models that a live test (the word "ok") showed dead: Regolo (HTTP 403), IteraCompute
# (access denied), the LLMTR creekside models (retired 2026-11-24), UnoRouter, AnyRouter, AgentRouter, Vyce, and the
# models that opencode, OpenRouter, Google, Routeway, MoonMath and NightRouter no longer have. A quota or a timeout stays.
# 2026-12-08: Claude models of the gateways and of the opencode Go plan (Fernando: the ones that do not come through
# the WS login). None goes through the WS login (checked 2026-12-08). Paid ones included. Fable included.
CLAUDE_RELAY = [
    "aihubmix/claude-haiku-4-5", "aihubmix/claude-haiku-5-5", "aihubmix/claude-opus-4-5",
    "aihubmix/claude-opus-4-5-think", "aihubmix/claude-opus-4-6", "aihubmix/claude-opus-4-6-think",
    "aihubmix/claude-opus-4-7", "aihubmix/claude-opus-4-7-think", "aihubmix/claude-opus-4-8",
    "aihubmix/claude-opus-4-8-think", "aihubmix/claude-opus-5", "aihubmix/claude-opus-5-5",
    "aihubmix/claude-sonnet-4-5", "aihubmix/claude-sonnet-4-5-think", "aihubmix/claude-sonnet-4-6",
    "aihubmix/claude-sonnet-4-6-think", "aihubmix/claude-sonnet-5", "aihubmix/claude-sonnet-5-5",
    "apinex/free/claude-opus-4.6", "apinex/free/claude-sonnet-4.6", "coarena/claude-haiku-5-5",
    "coarena/claude-opus-5-5", "coarena/claude-sonnet-5-5", "openrouter/~anthropic/claude-haiku-latest",
    "openrouter/~anthropic/claude-opus-latest", "openrouter/~anthropic/claude-sonnet-latest", "openrouter/anthropic/claude-haiku-4.5",
    "openrouter/anthropic/claude-haiku-5.5", "openrouter/anthropic/claude-opus-4.1", "openrouter/anthropic/claude-opus-4.5",
    "openrouter/anthropic/claude-opus-4.6", "openrouter/anthropic/claude-opus-4.7", "openrouter/anthropic/claude-opus-4.8",
    "openrouter/anthropic/claude-opus-5", "openrouter/anthropic/claude-opus-5.5", "openrouter/anthropic/claude-sonnet-4.5",
    "openrouter/anthropic/claude-sonnet-4.6", "openrouter/anthropic/claude-sonnet-5", "openrouter/anthropic/claude-sonnet-5.5",
    "orcarouter/anthropic/claude-haiku-4.5", "orcarouter/anthropic/claude-opus-4.5", "orcarouter/anthropic/claude-opus-4.6",
    "orcarouter/anthropic/claude-opus-4.6-fast", "orcarouter/anthropic/claude-opus-4.7", "orcarouter/anthropic/claude-opus-4.7-fast",
    "orcarouter/anthropic/claude-opus-4.8", "orcarouter/anthropic/claude-opus-5", "orcarouter/anthropic/claude-opus-5.5",
    "orcarouter/anthropic/claude-sonnet-4.6", "orcarouter/anthropic/claude-sonnet-5", "orcarouter/anthropic/claude-sonnet-5.5",
    "tokenharbor/claude-haiku-5.5", "tokenharbor/claude-opus-4.8", "tokenharbor/claude-opus-5",
    "tokenharbor/claude-opus-5-fast", "tokenharbor/claude-opus-5.5", "tokenharbor/claude-opus-5.5-fast",
    "tokenharbor/claude-sonnet-4.6", "tokenharbor/claude-sonnet-5", "tokenharbor/claude-sonnet-5.5",
    "aihubmix/claude-fable-5", "aihubmix/claude-fable-5-1", "aihubmix/claude-fable-5-2",
    "coarena/claude-fable-5", "coarena/claude-fable-5-1", "coarena/claude-fable-5-2",
    "openrouter/~anthropic/claude-fable-latest", "openrouter/anthropic/claude-fable-5", "openrouter/anthropic/claude-fable-5.1",
    "openrouter/anthropic/claude-fable-5.2", "orcarouter/anthropic/claude-fable-5", "orcarouter/anthropic/claude-fable-5.1",
    "orcarouter/anthropic/claude-fable-5.2", "tokenharbor/claude-fable-5", "tokenharbor/claude-fable-5.1",
    "tokenharbor/claude-fable-5.2", "tokenharbor/claude-fable-5.2-fast", "opencode-go/claude-haiku-5-5",
]


