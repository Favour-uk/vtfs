// VTFS — простая файловая система в виде модуля ядра Linux.
// Данные хранятся в оперативной памяти.

#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/mnt_idmapping.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#define MODULE_NAME "vtfs"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Favour Stephen");
MODULE_DESCRIPTION("A simple FS kernel module");

#define LOG(fmt, ...) pr_info("[" MODULE_NAME "]: " fmt, ##__VA_ARGS__)

// ---------------------------------------------------------------------------
// Часть 6. Хранилище данных в оперативной памяти
// ---------------------------------------------------------------------------
//
// Две таблицы:
//   vtfs_inodes  — сами объекты (файл или директория): содержимое, размер.
//   vtfs_dirents — имена: какое имя в какой директории на какой объект ссылается.
//
// Таблицы разделены, потому что одна inode может иметь несколько имён —
// это и есть жёсткая ссылка (часть 9).

#define VTFS_ROOT_INO 1000
#define VTFS_MAX_INODES 128
#define VTFS_MAX_DIRENTS 256
#define VTFS_NAME_LEN 64

struct vtfs_inode {
  int used;
  ino_t ino;
  umode_t mode;  // S_IFREG или S_IFDIR
  char *data;    // содержимое файла
  size_t size;   // длина содержимого
  size_t capacity;
  unsigned int nlink;  // сколько имён ссылается на эту inode
};

struct vtfs_dirent {
  int used;
  ino_t ino;     // на какую inode ссылается это имя
  ino_t parent;  // в какой директории лежит это имя
  char name[VTFS_NAME_LEN];
};

static struct vtfs_inode vtfs_inodes[VTFS_MAX_INODES];
static struct vtfs_dirent vtfs_dirents[VTFS_MAX_DIRENTS];
static ino_t vtfs_next_ino = VTFS_ROOT_INO + 1;

static const struct inode_operations vtfs_inode_ops;
static const struct file_operations vtfs_dir_ops;
static const struct file_operations vtfs_file_ops;

// Найти запись об объекте по номеру inode.
static struct vtfs_inode *vtfs_inode_find(ino_t ino) {
  int i;
  for (i = 0; i < VTFS_MAX_INODES; i++) {
    if (vtfs_inodes[i].used && vtfs_inodes[i].ino == ino) {
      return &vtfs_inodes[i];
    }
  }
  return NULL;
}

// Занять свободную строку в таблице объектов.
static struct vtfs_inode *vtfs_inode_alloc(umode_t mode) {
  int i;
  for (i = 0; i < VTFS_MAX_INODES; i++) {
    if (!vtfs_inodes[i].used) {
      struct vtfs_inode *vi = &vtfs_inodes[i];
      vi->used = 1;
      vi->ino = vtfs_next_ino++;
      vi->mode = mode;
      vi->data = NULL;
      vi->size = 0;
      vi->capacity = 0;
      vi->nlink = 1;
      return vi;
    }
  }
  return NULL;
}

// Освободить объект: память под содержимое и саму строку таблицы.
static void vtfs_inode_free(struct vtfs_inode *vi) {
  kfree(vi->data);
  vi->data = NULL;
  vi->size = 0;
  vi->capacity = 0;
  vi->used = 0;
}

// Найти имя внутри директории.
static struct vtfs_dirent *vtfs_dirent_find(ino_t parent, const char *name) {
  int i;
  for (i = 0; i < VTFS_MAX_DIRENTS; i++) {
    struct vtfs_dirent *de = &vtfs_dirents[i];
    if (de->used && de->parent == parent && !strcmp(de->name, name)) {
      return de;
    }
  }
  return NULL;
}

// Добавить имя в директорию.
static struct vtfs_dirent *vtfs_dirent_add(ino_t parent, const char *name, ino_t ino) {
  int i;
  if (strlen(name) >= VTFS_NAME_LEN) {
    return NULL;
  }
  for (i = 0; i < VTFS_MAX_DIRENTS; i++) {
    struct vtfs_dirent *de = &vtfs_dirents[i];
    if (!de->used) {
      de->used = 1;
      de->parent = parent;
      de->ino = ino;
      strscpy(de->name, name, VTFS_NAME_LEN);
      return de;
    }
  }
  return NULL;
}

// Пуста ли директория — нужно для rmdir (часть 7).
static int vtfs_dir_is_empty(ino_t ino) {
  int i;
  for (i = 0; i < VTFS_MAX_DIRENTS; i++) {
    if (vtfs_dirents[i].used && vtfs_dirents[i].parent == ino) {
      return 0;
    }
  }
  return 1;
}

// Построить inode ядра по нашей записи из таблицы.
static struct inode *vtfs_iget(struct super_block *sb, struct vtfs_inode *vi) {
  struct inode *inode = new_inode(sb);
  if (inode == NULL) {
    return NULL;
  }

  inode->i_ino = vi->ino;
  // Права 777 у всех объектов — своей системы прав у нас нет.
  inode_init_owner(&nop_mnt_idmap, inode, NULL, vi->mode | S_IRWXUGO);
  simple_inode_init_ts(inode);
  inode->i_op = &vtfs_inode_ops;
  inode->i_private = vi;

  if (S_ISDIR(vi->mode)) {
    inode->i_fop = &vtfs_dir_ops;
    set_nlink(inode, 2);  // "." и ".."
  } else {
    inode->i_fop = &vtfs_file_ops;
    set_nlink(inode, vi->nlink);
    i_size_write(inode, vi->size);
  }

  return inode;
}

// ---------------------------------------------------------------------------
// Часть 3-4. lookup и вывод содержимого директории
// ---------------------------------------------------------------------------

// Вызывается, когда ядро хочет узнать, что за объект скрывается за именем.
static struct dentry *vtfs_lookup(
    struct inode *parent_inode,
    struct dentry *child_dentry,
    unsigned int flag
) {
  struct vtfs_dirent *de;
  struct vtfs_inode *vi;
  struct inode *inode;

  de = vtfs_dirent_find(parent_inode->i_ino, child_dentry->d_name.name);
  if (de == NULL) {
    // Имени нет. Возвращаем NULL — ядро запомнит это как «отрицательный» dentry,
    // и команда вроде cat выдаст "No such file or directory".
    return NULL;
  }

  vi = vtfs_inode_find(de->ino);
  if (vi == NULL) {
    return NULL;
  }

  inode = vtfs_iget(parent_inode->i_sb, vi);
  if (inode == NULL) {
    return ERR_PTR(-ENOMEM);
  }

  d_add(child_dentry, inode);
  return NULL;
}

// Вызывается для директорий: перечисляет объекты внутри (нерекурсивно).
// Это то, что видит команда ls.
static int vtfs_iterate(struct file *filp, struct dir_context *ctx) {
  struct inode *inode = file_inode(filp);
  ino_t ino = inode->i_ino;
  loff_t skip;
  int i;

  // "." и ".." ядро умеет выдавать само.
  if (!dir_emit_dots(filp, ctx)) {
    return 0;
  }

  // ctx->pos после точек равен 2. Пропускаем уже выданные записи.
  skip = ctx->pos - 2;

  for (i = 0; i < VTFS_MAX_DIRENTS; i++) {
    struct vtfs_dirent *de = &vtfs_dirents[i];
    struct vtfs_inode *vi;
    unsigned char dtype;

    if (!de->used || de->parent != ino) {
      continue;
    }
    if (skip > 0) {
      skip--;
      continue;
    }

    vi = vtfs_inode_find(de->ino);
    dtype = (vi != NULL && S_ISDIR(vi->mode)) ? DT_DIR : DT_REG;

    if (!dir_emit(ctx, de->name, strlen(de->name), de->ino, dtype)) {
      return 0;
    }
    ctx->pos++;
  }

  return 0;
}

// ---------------------------------------------------------------------------
// Часть 5. Создание и удаление файлов
// ---------------------------------------------------------------------------

static int vtfs_create(
    struct mnt_idmap *idmap,
    struct inode *parent_inode,
    struct dentry *child_dentry,
    umode_t mode,
    bool excl
) {
  struct vtfs_inode *vi;
  struct inode *inode;
  const char *name = child_dentry->d_name.name;

  if (vtfs_dirent_find(parent_inode->i_ino, name) != NULL) {
    return -EEXIST;
  }

  vi = vtfs_inode_alloc(S_IFREG);
  if (vi == NULL) {
    return -ENOSPC;
  }

  if (vtfs_dirent_add(parent_inode->i_ino, name, vi->ino) == NULL) {
    vtfs_inode_free(vi);
    return -ENOSPC;
  }

  inode = vtfs_iget(parent_inode->i_sb, vi);
  if (inode == NULL) {
    return -ENOMEM;
  }

  d_add(child_dentry, inode);
  LOG("created file %s (ino %lu)\n", name, (unsigned long)vi->ino);
  return 0;
}

static int vtfs_unlink(struct inode *parent_inode, struct dentry *child_dentry) {
  struct vtfs_dirent *de;
  struct vtfs_inode *vi;
  const char *name = child_dentry->d_name.name;

  de = vtfs_dirent_find(parent_inode->i_ino, name);
  if (de == NULL) {
    return -ENOENT;
  }

  vi = vtfs_inode_find(de->ino);
  de->used = 0;  // убираем имя

  // Содержимое удаляем только когда исчезло последнее имя — см. часть 9.
  if (vi != NULL) {
    vi->nlink--;
    if (vi->nlink == 0) {
      vtfs_inode_free(vi);
    }
  }

  if (child_dentry->d_inode != NULL) {
    drop_nlink(child_dentry->d_inode);
  }

  LOG("unlinked %s\n", name);
  return 0;
}

// ---------------------------------------------------------------------------
// Часть 7. Создание и удаление директорий
// ---------------------------------------------------------------------------

// В ядре 7.0 mkdir возвращает struct dentry*, а не int.
// NULL означает успех, ERR_PTR(-код) — ошибку.
static struct dentry *vtfs_mkdir(
    struct mnt_idmap *idmap,
    struct inode *parent_inode,
    struct dentry *child_dentry,
    umode_t mode
) {
  struct vtfs_inode *vi;
  struct inode *inode;
  const char *name = child_dentry->d_name.name;

  if (vtfs_dirent_find(parent_inode->i_ino, name) != NULL) {
    return ERR_PTR(-EEXIST);
  }

  vi = vtfs_inode_alloc(S_IFDIR);
  if (vi == NULL) {
    return ERR_PTR(-ENOSPC);
  }

  if (vtfs_dirent_add(parent_inode->i_ino, name, vi->ino) == NULL) {
    vtfs_inode_free(vi);
    return ERR_PTR(-ENOSPC);
  }

  inode = vtfs_iget(parent_inode->i_sb, vi);
  if (inode == NULL) {
    return ERR_PTR(-ENOMEM);
  }

  inc_nlink(parent_inode);  // в родителе появилась ссылка ".."
  d_add(child_dentry, inode);
  LOG("created dir %s (ino %lu)\n", name, (unsigned long)vi->ino);
  return NULL;
}

static int vtfs_rmdir(struct inode *parent_inode, struct dentry *child_dentry) {
  struct vtfs_dirent *de;
  struct vtfs_inode *vi;
  const char *name = child_dentry->d_name.name;

  de = vtfs_dirent_find(parent_inode->i_ino, name);
  if (de == NULL) {
    return -ENOENT;
  }

  if (!vtfs_dir_is_empty(de->ino)) {
    return -ENOTEMPTY;
  }

  vi = vtfs_inode_find(de->ino);
  de->used = 0;
  if (vi != NULL) {
    vtfs_inode_free(vi);
  }

  drop_nlink(parent_inode);
  LOG("removed dir %s\n", name);
  return 0;
}

// ---------------------------------------------------------------------------
// Часть 8. Чтение и запись
// ---------------------------------------------------------------------------

static ssize_t vtfs_read(struct file *filp, char __user *buffer, size_t len, loff_t *offset) {
  struct inode *inode = file_inode(filp);
  struct vtfs_inode *vi = inode->i_private;
  size_t available;

  if (vi == NULL) {
    return -EINVAL;
  }
  if (*offset >= (loff_t)vi->size) {
    return 0;  // конец файла
  }

  available = vi->size - (size_t)*offset;
  if (len > available) {
    len = available;
  }

  // buffer находится в user space — напрямую обращаться нельзя.
  if (copy_to_user(buffer, vi->data + *offset, len)) {
    return -EFAULT;
  }

  *offset += len;
  return (ssize_t)len;
}

static ssize_t vtfs_write(struct file *filp, const char __user *buffer, size_t len, loff_t *offset) {
  struct inode *inode = file_inode(filp);
  struct vtfs_inode *vi = inode->i_private;
  size_t need;

  if (vi == NULL) {
    return -EINVAL;
  }

  need = (size_t)*offset + len;

  // При необходимости увеличиваем буфер под содержимое.
  if (need > vi->capacity) {
    char *grown = krealloc(vi->data, need, GFP_KERNEL);
    if (grown == NULL) {
      return -ENOMEM;
    }
    // Если запись идёт за текущий конец файла, дыру заполняем нулями.
    if ((size_t)*offset > vi->size) {
      memset(grown + vi->size, 0, (size_t)*offset - vi->size);
    }
    vi->data = grown;
    vi->capacity = need;
  }

  if (copy_from_user(vi->data + *offset, buffer, len)) {
    return -EFAULT;
  }

  *offset += len;
  if (need > vi->size) {
    vi->size = need;
    i_size_write(inode, vi->size);
  }

  return (ssize_t)len;
}

// ---------------------------------------------------------------------------
// Часть 9. Жёсткие ссылки
// ---------------------------------------------------------------------------

// Новое имя указывает на уже существующую inode. Содержимое не копируется.
static int vtfs_link(
    struct dentry *old_dentry,
    struct inode *parent_dir,
    struct dentry *new_dentry
) {
  struct inode *inode = d_inode(old_dentry);
  struct vtfs_inode *vi = inode->i_private;
  const char *name = new_dentry->d_name.name;

  if (vi == NULL) {
    return -EINVAL;
  }
  if (S_ISDIR(vi->mode)) {
    return -EPERM;  // жёсткие ссылки на директории не поддерживаются
  }
  if (vtfs_dirent_find(parent_dir->i_ino, name) != NULL) {
    return -EEXIST;
  }

  if (vtfs_dirent_add(parent_dir->i_ino, name, vi->ino) == NULL) {
    return -ENOSPC;
  }

  vi->nlink++;
  inc_nlink(inode);
  ihold(inode);
  d_instantiate(new_dentry, inode);

  LOG("linked %s -> ino %lu\n", name, (unsigned long)vi->ino);
  return 0;
}

// ---------------------------------------------------------------------------
// Таблицы обработчиков
// ---------------------------------------------------------------------------

static const struct inode_operations vtfs_inode_ops = {
    .lookup = vtfs_lookup,
    .create = vtfs_create,
    .unlink = vtfs_unlink,
    .mkdir = vtfs_mkdir,
    .rmdir = vtfs_rmdir,
    .link = vtfs_link,
};

static const struct file_operations vtfs_dir_ops = {
    .iterate_shared = vtfs_iterate,  // в ядре 7.0 поле .iterate удалено
    .llseek = generic_file_llseek,
};

static const struct file_operations vtfs_file_ops = {
    .read = vtfs_read,
    .write = vtfs_write,
    .llseek = generic_file_llseek,
};

// ---------------------------------------------------------------------------
// Часть 2. Монтирование
// ---------------------------------------------------------------------------

// В ядре 7.0 заполнение super_block вызывается из fs_context,
// поэтому вторым аргументом идёт сам контекст, а не data/silent.
static int vtfs_fill_super(struct super_block *sb, struct fs_context *fc) {
  struct vtfs_inode *root;
  struct inode *inode;

  sb->s_magic = 0x56544653;  // "VTFS"
  sb->s_blocksize = PAGE_SIZE;
  sb->s_blocksize_bits = PAGE_SHIFT;

  // Корневая директория всегда имеет номер 1000.
  root = &vtfs_inodes[0];
  root->used = 1;
  root->ino = VTFS_ROOT_INO;
  root->mode = S_IFDIR;
  root->data = NULL;
  root->size = 0;
  root->capacity = 0;
  root->nlink = 2;

  inode = vtfs_iget(sb, root);
  if (inode == NULL) {
    return -ENOMEM;
  }

  sb->s_root = d_make_root(inode);
  if (sb->s_root == NULL) {
    return -ENOMEM;
  }

  LOG("super block filled, root ino %d\n", VTFS_ROOT_INO);
  return 0;
}

// Старый API (.mount + mount_nodev) из ядра удалён. Теперь монтирование
// идёт через fs_context: ядро создаёт контекст, мы кладём в него свои
// обработчики, и ядро вызывает get_tree для построения дерева ФС.
//
// get_tree_nodev — аналог прежнего mount_nodev: наша ФС не лежит
// на физическом устройстве, данные только в оперативной памяти.
static int vtfs_get_tree(struct fs_context *fc) {
  int ret = get_tree_nodev(fc, vtfs_fill_super);
  if (ret != 0) {
    pr_err("[" MODULE_NAME "]: can't mount file system: %d\n", ret);
  } else {
    LOG("mounted successfully\n");
  }
  return ret;
}

static const struct fs_context_operations vtfs_context_ops = {
    .get_tree = vtfs_get_tree,
};

// Вызывается при монтировании: ядро просит нас подготовить контекст.
static int vtfs_init_fs_context(struct fs_context *fc) {
  fc->ops = &vtfs_context_ops;
  return 0;
}

static void vtfs_kill_sb(struct super_block *sb) {
  int i;
  kill_anon_super(sb);
  // Отпускаем память: ФС жила в RAM, перезапуск её не переживает.
  for (i = 0; i < VTFS_MAX_INODES; i++) {
    if (vtfs_inodes[i].used) {
      vtfs_inode_free(&vtfs_inodes[i]);
    }
  }
  memset(vtfs_dirents, 0, sizeof(vtfs_dirents));
  vtfs_next_ino = VTFS_ROOT_INO + 1;
  LOG("super block is destroyed, unmounted successfully\n");
}

static struct file_system_type vtfs_fs_type = {
    .owner = THIS_MODULE,
    .name = "vtfs",
    .init_fs_context = vtfs_init_fs_context,
    .kill_sb = vtfs_kill_sb,
};

// ---------------------------------------------------------------------------
// Часть 1. Загрузка и выгрузка модуля
// ---------------------------------------------------------------------------

static int __init vtfs_init(void) {
  int ret = register_filesystem(&vtfs_fs_type);
  if (ret != 0) {
    pr_err("[" MODULE_NAME "]: can't register file system: %d\n", ret);
    return ret;
  }
  LOG("VTFS joined the kernel\n");
  return 0;
}

static void __exit vtfs_exit(void) {
  unregister_filesystem(&vtfs_fs_type);
  LOG("VTFS left the kernel\n");
}

module_init(vtfs_init);
module_exit(vtfs_exit);
