#include <linux/cdev.h>
#include <linux/ctype.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include "joke_module.h"
/* Kernel objects used to register the character device and expose it as /dev/joke. */
static dev_t joke_devno;
static struct cdev joke_cdev;
static struct class *joke_class;
/* Dynamic joke list required by the task: jokes is a char ** and each jokes[i] points to one allocated string. */
static char **jokes;
static unsigned int joke_count;
static char password[MAX_PASSWORD_LEN] = DEFAULT_PASSWORD;
/* Every command writes its result or error here; joke_read returns this buffer to the user. */
static char response_buffer[RESPONSE_BUFFER_LEN];
static size_t response_len;
static int selected_joke = -1;
static int last_displayed_joke = -1;
/* Slovenian alphabet for Caesar encoding. Sumniki are written as UTF-8 byte escapes so the source file stays ASCII. */
static const char *const alphabet_lower[] = {
	"a", "b", "c", "\304\215", "d", "e", "f", "g", "h", "i",
	"j", "k", "l", "m", "n", "o", "p", "r", "s", "\305\241",
	"t", "u", "v", "z", "\305\276",
};
static const char *const alphabet_upper[] = {
	"A", "B", "C", "\304\214", "D", "E", "F", "G", "H", "I",
	"J", "K", "L", "M", "N", "O", "P", "R", "S", "\305\240",
	"T", "U", "V", "Z", "\305\275",
};
static void set_response(const char *fmt, ...)
{
	va_list args;
	/* vscnprintf formats the message and guarantees a terminated buffer. */
	va_start(args, fmt);
	response_len = vscnprintf(response_buffer, RESPONSE_BUFFER_LEN, fmt, args);
	va_end(args);
}
static bool ends_with_newline(const char *value)
{
	size_t len = strlen(value);
	return len > 0 && value[len - 1] == '\n';
}
static void set_error_no_joke(void)
{
	set_response("Napaka: sala ni bila nastavljena.\n");
}
static bool is_numeric_value(const char *value)
{
	size_t i;
	size_t len = strlen(value);
	if (len == 0 || len >= MAX_PASSWORD_LEN)
		return false;
	/* Every character in the password must be a decimal digit. */
	for (i = 0; i < len; i++) {
		if (!isdigit((unsigned char)value[i]))
			return false;
	}
	return true;
}
static bool password_matches(const char *candidate)
{
	return strcmp(password, candidate) == 0;
}
/* Trim spaces and remove optional quotes around one command field. */
static char *normalize_field(char *field)
{
	size_t len;
	char *value = strim(field);
	len = strlen(value);
	/* If the argument is written in quotes, remove only the outer quotes. */
	if (len >= 2 && value[0] == '"' && value[len - 1] == '"') {
		value[len - 1] = '\0';
		return value + 1;
	}
	return value;
}
/* Split a command like add_joke | "pass" | "joke" into fields. The first field is the command name, the rest are arguments. */
static int split_command(char *command, char **fields, int max_fields)
{
	int count = 0;
	char *part;
	/* strsep changes command in place and returns one field at a time. */
	while ((part = strsep(&command, "|")) != NULL) {
		if (count == max_fields)
			return -E2BIG;
		fields[count++] = normalize_field(part);
	}
	return count;
}
/* Put one existing joke into response_buffer and mark it as selected and last displayed. That state is later used by encode and delete. */
static void show_plain_joke(unsigned int index)
{
	if (index >= joke_count || !jokes[index]) {
		set_response("Napaka: sala z izbranim id-jem ne obstaja.\n");
		return;
	}
	response_len = scnprintf(response_buffer, RESPONSE_BUFFER_LEN, "%s%s",
				 jokes[index],
				 ends_with_newline(jokes[index]) ? "" : "\n");
	/* selected_joke is for encode, last_displayed_joke is for delete. */
	selected_joke = index;
	last_displayed_joke = index;
}
/* Return byte length of the current UTF-8 character. This prevents cutting multi-byte letters like c/s/z with caron in half. */
static size_t utf8_char_len(unsigned char first)
{
	/* UTF-8 leading bits tell how many bytes the character uses. */
	if ((first & 0x80) == 0)
		return 1;
	if ((first & 0xe0) == 0xc0)
		return 2;
	if ((first & 0xf0) == 0xe0)
		return 3;
	if ((first & 0xf8) == 0xf0)
		return 4;
	return 1;
}
/* Find the current character in the lower or upper Slovenian alphabet. The returned index is used for Caesar shifting. */
static int match_alphabet_letter(const char *input, bool *upper)
{
	unsigned int i;
	for (i = 0; i < ARRAY_SIZE(alphabet_lower); i++) {
		/* Compare by strlen because sumniki use two UTF-8 bytes. */
		if (strncmp(input, alphabet_lower[i], strlen(alphabet_lower[i])) == 0) {
			*upper = false;
			return i;
		}
		if (strncmp(input, alphabet_upper[i], strlen(alphabet_upper[i])) == 0) {
			*upper = true;
			return i;
		}
	}
	return -1;
}
/* Append bytes to the encoded output buffer and keep it null-terminated. If there is not enough space, return an error. */
static int append_bytes(char *dst, size_t dst_size, size_t *pos,
			const char *src, size_t len)
{
	if (*pos + len >= dst_size)
		return -ENOSPC;
	/* pos tracks where the next encoded bytes should be written. */
	memcpy(dst + *pos, src, len);
	*pos += len;
	dst[*pos] = '\0';
	return 0;
}
/* Caesar-encode the selected joke using repeated numeric password digits. Letters are shifted in the Slovenian alphabet, other characters are copied. */
static void encode_selected_joke(void)
{
	const char *plain;
	size_t i = 0;
	size_t out = 0;
	size_t char_pos = 0;
	size_t pass_len = strlen(password);
	/* Encoding is allowed only after set_joke or set_random_joke selected a joke. */
	if (selected_joke < 0 || selected_joke >= joke_count || !jokes[selected_joke]) {
		set_error_no_joke();
		return;
	}
	plain = jokes[selected_joke];
	response_buffer[0] = '\0';
	/* Walk through the input by bytes, but advance whole UTF-8 characters. */
	while (plain[i] != '\0') {
		bool upper = false;
		int alphabet_index;
		unsigned int shift;
		unsigned int shifted_index;
		const char *encoded;
		size_t input_len;
		int ret;
		/* Password digit is reused cyclically: 222111 then 222111 again. */
		shift = password[char_pos % pass_len] - '0';
		char_pos++;
		alphabet_index = match_alphabet_letter(plain + i, &upper);
		if (alphabet_index >= 0) {
			/* Shift inside alphabet and wrap around with modulo. */
			shifted_index = (alphabet_index + shift) % ARRAY_SIZE(alphabet_lower);
			encoded = upper ? alphabet_upper[shifted_index] :
					  alphabet_lower[shifted_index];
			ret = append_bytes(response_buffer, RESPONSE_BUFFER_LEN, &out,
					   encoded, strlen(encoded));
			i += strlen(upper ? alphabet_upper[alphabet_index] :
				    alphabet_lower[alphabet_index]);
		} else {
			/* Non-letters, spaces, punctuation, and unknown UTF-8 chars stay unchanged. */
			input_len = utf8_char_len((unsigned char)plain[i]);
			ret = append_bytes(response_buffer, RESPONSE_BUFFER_LEN, &out,
					   plain + i, input_len);
			i += input_len;
		}
		if (ret) {
			set_response("Napaka: kodirana sala je predolga.\n");
			return;
		}
	}
	if (out + 1 < RESPONSE_BUFFER_LEN && (out == 0 || response_buffer[out - 1] != '\n'))
		response_buffer[out++] = '\n';
	response_buffer[out] = '\0';
	response_len = out;
	/* Encoded joke was displayed, so delete_last_displayed_joke may delete it. */
	last_displayed_joke = selected_joke;
}
/* Remove one joke from memory, compact the array so there is no hole, and clear selected indexes because old ids may change. */
static void delete_joke(unsigned int index)
{
	unsigned int i;
	kfree(jokes[index]);
	/* Move all later jokes one position left, so the array stays compact. */
	for (i = index; i + 1 < joke_count; i++)
		jokes[i] = jokes[i + 1];
	joke_count--;
	/* Clear the old last slot and invalidate saved indexes. */
	jokes[joke_count] = NULL;
	selected_joke = -1;
	last_displayed_joke = -1;
}
/* Command: set_password | "oldpassword" | "newpassword". Old password must match and the new one must contain only digits. */
static void handle_set_password(char **fields, int field_count)
{
	if (field_count != 3) {
		set_response("Napaka: uporaba je set_password | \"staro\" | \"novo\".\n");
		return;
	}
	if (!password_matches(fields[1])) {
		set_response("Napaka: staro geslo se ne ujema.\n");
		return;
	}
	if (!is_numeric_value(fields[2])) {
		set_response("Napaka: geslo lahko vsebuje samo numericne vrednosti.\n");
		return;
	}
	/* strscpy safely copies the new password into the fixed-size password buffer. */
	strscpy(password, fields[2], sizeof(password));
	set_response("OK: geslo je nastavljeno.\n");
}
/* Command: set_random_joke. It chooses a random existing joke, or reports an error if the list is empty. */
static void handle_set_random_joke(int field_count)
{
	unsigned int index;
	if (field_count != 1) {
		set_response("Napaka: uporaba je set_random_joke.\n");
		return;
	}
	if (joke_count == 0) {
		set_response("Napaka: seznam sal je prazen.\n");
		return;
	}
	/* Modulo maps a random 32-bit value into the range 0..joke_count-1. */
	index = get_random_u32() % joke_count;
	show_plain_joke(index);
}
/* Command: set_joke | id. User id is 1-based, while the C array is 0-based, so the code displays id - 1. */
static void handle_set_joke(char **fields, int field_count)
{
	int id;
	if (field_count != 2) {
		set_response("Napaka: uporaba je set_joke | id.\n");
		return;
	}
	if (kstrtoint(fields[1], 10, &id) || id < 1 || id > joke_count) {
		set_response("Napaka: sala z izbranim id-jem ne obstaja.\n");
		return;
	}
	/* Convert user id 1..n into C index 0..n-1. */
	show_plain_joke(id - 1);
}
/* Command: add_joke | "password" | "joke". It checks full list first, then password, then joke length, matching the task order. */
static void handle_add_joke(char **fields, int field_count)
{
	char *copy;
	size_t joke_len;
	if (field_count != 3) {
		set_response("Napaka: uporaba je add_joke | \"geslo\" | \"sala\".\n");
		return;
	}
	/* Task lists this error first, so full list is checked before password. */
	if (joke_count >= MAX_JOKES) {
		set_response("Napaka: v seznamu je ze maksimalno dovoljeno stevilo sal.\n");
		return;
	}
	if (!password_matches(fields[1])) {
		set_response("Napaka: geslo se ne ujema.\n");
		return;
	}
	joke_len = strlen(fields[2]);
	if (joke_len == 0 || joke_len > MAX_JOKE_LEN) {
		set_response("Napaka: sala je predolga ali prazna.\n");
		return;
	}
	/* kstrdup allocates kernel memory and copies the joke text into it. */
	copy = kstrdup(fields[2], GFP_KERNEL);
	if (!copy) {
		set_response("Napaka: ni dovolj pomnilnika za novo salo.\n");
		return;
	}
	/* Store pointer at the next free slot, then increase number of jokes. */
	jokes[joke_count++] = copy;
	set_response("OK: sala je dodana.\n");
}
/* Command: delete_last_displayed_joke | "password". It deletes only the last displayed joke after the password is verified. */
static void handle_delete_last_displayed_joke(char **fields, int field_count)
{
	if (field_count != 2) {
		set_response("Napaka: uporaba je delete_last_displayed_joke | \"geslo\".\n");
		return;
	}
	if (last_displayed_joke < 0 || last_displayed_joke >= joke_count) {
		set_error_no_joke();
		return;
	}
	/* Deleting is protected by password because it changes stored data. */
	if (!password_matches(fields[1])) {
		set_response("Napaka: geslo se ne ujema.\n");
		return;
	}
	delete_joke(last_displayed_joke);
	set_response("OK: zadnja izpisana sala je odstranjena.\n");
}
/* Dispatch command name to the matching handler. Unknown commands and invalid argument counts are reported through response_buffer. */
static void handle_command(char *command)
{
	char *fields[3];
	int field_count;
	field_count = split_command(command, fields, ARRAY_SIZE(fields));
	/* More fields than expected usually means the command format is wrong. */
	if (field_count < 0) {
		set_response("Napaka: ukaz vsebuje prevec argumentov.\n");
		return;
	}
	if (field_count < 1) {
		set_response("Napaka: prazen ukaz.\n");
		return;
	}
	if (fields[0][0] == '\0') {
		set_response("Napaka: prazen ukaz.\n");
		return;
	}
	/* First field selects which command handler should run. */
	if (strcmp(fields[0], CMD_SET_PASSWORD) == 0)
		handle_set_password(fields, field_count);
	else if (strcmp(fields[0], CMD_SET_RANDOM_JOKE) == 0)
		handle_set_random_joke(field_count);
	else if (strcmp(fields[0], CMD_SET_JOKE) == 0)
		handle_set_joke(fields, field_count);
	else if (strcmp(fields[0], CMD_ADD_JOKE) == 0)
		handle_add_joke(fields, field_count);
	else if (strcmp(fields[0], CMD_DELETE_LAST_DISPLAYED_JOKE) == 0)
		handle_delete_last_displayed_joke(fields, field_count);
	else if (strcmp(fields[0], CMD_ENCODE_JOKE) == 0) {
		if (field_count != 1)
			set_response("Napaka: uporaba je encode_joke.\n");
		else
			encode_selected_joke();
	}
	else
		set_response("Napaka: neznan ukaz.\n");
}
/* Read returns the last prepared response or error message. It does not execute commands, it only copies response_buffer to user space. */
static ssize_t joke_read(struct file *file, char __user *ubuf,
			 size_t count, loff_t *ppos)
{
	/* simple_read_from_buffer copies from kernel response_buffer to user buffer. */
	return simple_read_from_buffer(ubuf, count, ppos,
				       response_buffer, response_len);
}
/* Write copies a command from user space into a kernel buffer using copy_from_user. Then it trims the command and executes it. */
static ssize_t joke_write(struct file *file, const char __user *ubuf,
			  size_t count, loff_t *ppos)
{
	char command[COMMAND_BUFFER_LEN];
	size_t len;
	/* Reject too long command because command is a fixed stack buffer. */
	if (count >= COMMAND_BUFFER_LEN) {
		set_response("Napaka: ukaz je predolg.\n");
		return count;
	}
	len = count;
	/* User memory must be copied with copy_from_user in kernel code. */
	if (copy_from_user(command, ubuf, len))
		return -EFAULT;
	/* Add string terminator before parsing command as a C string. */
	command[len] = '\0';
	handle_command(strim(command));
	*ppos = 0;
	return count;
}
/* Only read and write are needed by this assignment. No open or release handlers are added because they are not required. */
static const struct file_operations joke_fops = {
	.owner = THIS_MODULE,
	/* cat /dev/joke calls this read function. */
	.read = joke_read,
	/* echo ... > /dev/joke or tee /dev/joke calls this write function. */
	.write = joke_write,
};
/* Free all allocated joke strings and then the pointer array itself. This is used on module unload and on failed initialization. */
static void free_all_jokes(void)
{
	unsigned int i;
	if (!jokes)
		return;
	/* Free every individual joke string first. */
	for (i = 0; i < joke_count; i++)
		kfree(jokes[i]);
	/* Then free the array that stored the joke pointers. */
	kfree(jokes);
	jokes = NULL;
	joke_count = 0;
}
/* Module load: allocate module state, register the character device, and create /dev/joke. Error paths undo already allocated resources. */
static int __init joke_module_init(void)
{
	int ret;
	struct device *device;
	/* Allocate an empty pointer array for at most MAX_JOKES jokes. */
	jokes = kcalloc(MAX_JOKES, sizeof(*jokes), GFP_KERNEL);
	if (!jokes)
		return -ENOMEM;
	set_error_no_joke();
	/* Reserve a major/minor number for one character device. */
	ret = alloc_chrdev_region(&joke_devno, 0, 1, DEVICE_NAME);
	if (ret)
		goto free_jokes;
	/* Connect our file operations with the cdev object. */
	cdev_init(&joke_cdev, &joke_fops);
	joke_cdev.owner = THIS_MODULE;
	/* Add the character device to the kernel. */
	ret = cdev_add(&joke_cdev, joke_devno, 1);
	if (ret)
		goto unregister_region;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	joke_class = class_create(CLASS_NAME);
#else
	joke_class = class_create(THIS_MODULE, CLASS_NAME);
#endif
	if (IS_ERR(joke_class)) {
		ret = PTR_ERR(joke_class);
		goto delete_cdev;
	}
	/* Create /dev/joke through the device class. */
	device = device_create(joke_class, NULL, joke_devno, NULL, DEVICE_NAME);
	if (IS_ERR(device)) {
		ret = PTR_ERR(device);
		goto destroy_class;
	}
	pr_info("joke_module: /dev/%s created with major=%d minor=%d\n",
		DEVICE_NAME, MAJOR(joke_devno), MINOR(joke_devno));
	return 0;
destroy_class:
	/* Error cleanup runs in reverse order of successful initialization. */
	class_destroy(joke_class);
delete_cdev:
	cdev_del(&joke_cdev);
unregister_region:
	unregister_chrdev_region(joke_devno, 1);
free_jokes:
	free_all_jokes();
	return ret;
}
/* Module unload: destroy /dev/joke, unregister the character device, and free all joke memory. This reverses the init function. */
static void __exit joke_module_exit(void)
{
	/* Remove user-visible device node first, then unregister kernel objects. */
	device_destroy(joke_class, joke_devno);
	class_destroy(joke_class);
	cdev_del(&joke_cdev);
	unregister_chrdev_region(joke_devno, 1);
	/* Last step frees all dynamically allocated joke memory. */
	free_all_jokes();
	pr_info("joke_module: /dev/%s removed\n", DEVICE_NAME);
}
module_init(joke_module_init);
module_exit(joke_module_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Srecko Ivanovic");
MODULE_DESCRIPTION("NPO Linux character device module that stores and encodes jokes");
