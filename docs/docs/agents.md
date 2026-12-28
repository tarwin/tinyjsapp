---
title: "coding agents"
---

# coding agents

<p class="tagline">let an agent run your app and see what it did</p>

An agent that changes your app should be able to check the result. `tinyjs mcp` lets it start the app, read its pages, click, type, take pictures and read errors. It speaks the [Model Context Protocol](https://modelcontextprotocol.io), which most coding agents support.

## setting it up {#setup}

Put this in `.mcp.json` in your project's folder. Claude Code reads it from there. Most other agents take the same block in a settings file of their own:

```json
{
  "mcpServers": {
    "tinyjs": { "command": "tinyjs", "args": ["mcp"] }
  }
}
```

On Windows `tinyjs` is a `.cmd` file, which some agents can't start directly. Use `"command": "cmd", "args": ["/c", "tinyjs", "mcp"]` there.

If your agent starts servers somewhere other than your project's folder, add the folder: `["mcp", "/path/to/myapp"]`.

Then ask for something like "add a delete button to each note, and check that it works in the app".

## what it can do {#tools}

| tool | |
|---|---|
| `app_start` | start the app with [`tinyjs dev`](./cli#dev), or connect to the one you have running. With `fresh_data` it starts with an empty data folder instead of your own data |
| `app_stop` | stop it, if the agent started it |
| `app_windows` | the open windows |
| `app_log` | what the backend printed, errors in pages, and dialogs that opened |
| `page_outline` | the page as text, with a short name for each button and field |
| `page_screenshot` | a picture of the page, also when its window is hidden or behind others |
| `page_click`, `page_type`, `page_select`, `page_press` | use the page |
| `page_wait` | wait for a text or an element |
| `page_eval` | run JavaScript in the page |
| `backend_call` | call a function of the backend's [`api`](./backend#api) |
| `app_event` | choose a menu or tray item, press a global hotkey, open a link or files, drop files |
| `app_dialog` | say how to answer the next dialog |

Saving a file reloads the app as usual, and the agent's connection comes back by itself.

If a dialog opens that the agent gave no answer for, the real one appears and waits for you. In [tests](./testing) it's cancelled instead.

An agent can turn what it tried into a test. [`tinyjs test`](./testing) uses the same calls under the same names.

## who can connect {#security}

Only `tinyjs dev` and `tinyjs test` can be controlled like this. The code isn't in a built app.

It listens on a private socket, never on a network port, so web pages and other computers can't reach it. A program has to run as you, and read a key from `.build/control.json` first.

With it, an agent can do whatever your app can: run your backend's functions and read the data the app has open. Start it with `fresh_data` when that data is real. If your app shows other people's content, such as mail or web pages, remember that the agent reads that too, and that text can be written to mislead it.
