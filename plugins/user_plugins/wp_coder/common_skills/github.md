# github — работа с GitHub из wp_coder

## Авторизация (один раз, до задач)

```bash
gh auth status        # показывает аккаунт и права
```

Если `gh` не установлен или не авторизован:

```bash
sudo apt install gh
gh auth login          # браузер или токен; токен хранит сам gh
```

Важно понимать разницу:

- **SSH-ключ** (`git@github.com:<user>/<repo>.git`) позволяет `git push`
  и `git pull` в **существующий** репозиторий. Пароль не спрашивается.
- **Создать новый репозиторий** через SSH нельзя. Для этого нужен
  API-токен, который хранит `gh`. Поэтому `repo_create` идёт через `gh`,
  а не через `git`.

Никогда не записывай токен в файлы проекта, `.git/config`, `.env` или
сообщения коммитов. Токен живёт только в `gh`.

## Новый независимый проект (главный сценарий)

Проект wp_coder создаётся **отдельно** от `llama-gui`, под тем же
автором. Чужой репозиторий не трогаем.

1. Создай каталог проекта и инициализируй git:

   ```bash
   mkdir -p <project> && cd <project>
   git init -b main
   git config user.name  "<имя автора>"
   git config user.email "<email автора>"
   ```

2. Проверь `.gitignore` **до** первого коммита. В нём не должно быть
   секретов: `.env`, `wp-config.php`, `*.key`, `uploads/`, `vendor/`,
   `node_modules/`.

3. Сделай первый коммит (`git_add` по конкретным путям, не `-A` вслепую;
   `git_commit`).

4. Создай удалённый репозиторий и отправь:

   ```
   github_write action=repo_create name=<project> description="..."
   ```

   Инструмент выполнит `gh repo create <project> --source <project_dir>
   --remote origin --push`. После этого `origin` уже настроен на SSH.

5. Дальнейшие изменения: `git_status` → `git_diff` → `git_add` →
   `git_commit` → `git_push`.

## Ветки и pull request

- `main` — стабильная ветка; работа — в `feature/<кратко>`.
- `git_branch` (создать), `git_checkout` (переключить).
- PR открывается из feature-ветки в `main`:
  `github_write action=pr_create title="..." body="..." base=main head=feature/...`
- Перед PR: `git_status`, `git_diff`, прогон тестов/линтера проекта.
- Ревью и обсуждение: `github action=pr_list`, `github action=pr_view number=N`.

## Issues, релизы, CI

- `github action=issue_list`, `github_write action=issue_create`.
- `github action=run_list` — статус GitHub Actions.
- `github_write action=release_create tag=v1.0.0 title="..." body="..."`.

## Экономия контекста

- Списки всегда ограничены (`limit`, максимум 100). Не проси «всё».
- Читай diff и списки точечно (`path` у `git_diff`, `repo` у `github`).
- Тело PR/issue — кратко: суть и что проверено, без дампа логов.

## Чего не делать

- Не пушить секреты и не коммитить `.env`/`wp-config.php`.
- Не делать `git push --force` и не переписывать историю без явной просьбы.
- Не создавать репозиторий под чужим владельцем/организацией без
  подтверждения человека.
- Не смешивать независимый проект с репозиторием `llama-gui`.
