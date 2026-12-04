# Daily Briefing

Compile a personalised daily briefing: date, weather for the user's city, news
on the user's interests, and pending scheduled jobs, gathered by one script.

## Script
- entry: scripts/main.lua
- args: {"city": {"type": "string"}, "interests": {"type": "string", "description": "comma-separated topics"}}
- run with: lua_run_script path=/spiffs/skills/daily-briefing/scripts/main.lua args={"city":"Manchester","interests":"embedded systems, AI"}
- returns: {date, weather, news = {topic = search result}, jobs} for you to
  summarise in 5-10 bullet points in the user's language.

## When to use
When the user asks for a daily briefing, a morning update, or "what's new
today"; also as a heartbeat or cron task. Read USER.md first for the city
and interests, then pass them as args.

## Origin
packaged
