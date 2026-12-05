// SPDX-License-Identifier: GPL-2.0-only
/*
 * PX4 multi-device power manager (px4_mldev.c)
 *
 * Copyright (c) 2018-2021 nns779
 */

#include "print_format.h"
#include "px4_mldev.h"

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/device.h>

static LIST_HEAD(px4_mldev_list);
static DEFINE_MUTEX(px4_mldev_glock);

static bool px4_mldev_get_chrdev_status(struct px4_mldev *mldev,
				       unsigned int dev_id);
static bool px4_mldev_has_power_user(struct px4_mldev *mldev,
				     unsigned int dev_id);
static bool px4_mldev_is_power_interlocking_required(struct px4_mldev *mldev,
						     unsigned int dev_id);

bool px4_mldev_search(unsigned long long serial_number,
		      struct px4_mldev **mldev)
{
	struct px4_mldev *m;

	*mldev = NULL;

	mutex_lock(&px4_mldev_glock);
	list_for_each_entry(m, &px4_mldev_list, list) {
		if (m->serial_number == serial_number) {
			/* Keep the object alive until px4_mldev_add() attaches the device */
			if (kref_get_unless_zero(&m->kref))
				*mldev = m;
			break;
		}
	}
	mutex_unlock(&px4_mldev_glock);

	return (*mldev) ? true : false;
}

int px4_mldev_alloc(struct px4_mldev **mldev,  enum px4_mldev_mode mode,
		    struct px4_device *px4,
		    int (*backend_set_power)(struct px4_device *, bool))
{
	int i, j;
	unsigned int dev_id = px4->serial.dev_id - 1;
	struct px4_mldev *m;

	dev_dbg(px4->dev,
		"px4_mldev_alloc: serial_number: %014llu, dev_id: %u\n",
		px4->serial.serial_number, dev_id + 1);

	if (dev_id > 1)
		return -EINVAL;

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	kref_init(&m->kref);
	mutex_init(&m->lock);
	m->mode = mode;
	m->serial_number = px4->serial.serial_number;
	for (i = 0; i < 2; i++) {
		m->dev[i] = (i == dev_id) ? px4 : NULL;
		m->power_state[i] = false;
		m->card_state[i] = false;
		for (j = 0; j < 4; j++)
			m->chrdev_state[i][j] = false;
	}
	m->backend_set_power = backend_set_power;

	mutex_lock(&px4_mldev_glock);
	list_add_tail(&m->list, &px4_mldev_list);
	mutex_unlock(&px4_mldev_glock);

	*mldev = m;

	return 0;
}

static void px4_mldev_release(struct kref *kref)
{
	struct px4_mldev *mldev = container_of(kref, struct px4_mldev, kref);

	pr_debug("px4_mldev_release: serial_number: %014llu\n",
		 mldev->serial_number);

	mutex_lock(&px4_mldev_glock);
	list_del(&mldev->list);
	mutex_unlock(&px4_mldev_glock);

	mutex_destroy(&mldev->lock);
	kfree(mldev);

	return;
}

int px4_mldev_add(struct px4_mldev *mldev, struct px4_device *px4)
{
	int ret = 0, i;
	unsigned int dev_id = px4->serial.dev_id - 1;

	dev_dbg(px4->dev,
		"px4_mldev_add: serial_number: %014llu, dev_id: %u\n",
		mldev->serial_number, dev_id + 1);

	if (dev_id > 1) {
		ret = -EINVAL;
		goto fail;
	}

	mutex_lock(&mldev->lock);

	if (mldev->dev[dev_id]) {
		ret = -EALREADY;
		goto exit;
	}

	mldev->power_state[dev_id] = false;
	mldev->card_state[dev_id] = false;
	for (i = 0; i < 4; i++)
		mldev->chrdev_state[dev_id][i] = false;

	if (px4_mldev_is_power_interlocking_required(mldev, (dev_id) ? 0 : 1)) {
		ret = mldev->backend_set_power(px4, true);
		if (ret)
			goto exit;

		mldev->power_state[dev_id] = true;
	}

	/* The reference acquired by px4_mldev_search() now belongs to this device */
	mldev->dev[dev_id] = px4;

exit:
	mutex_unlock(&mldev->lock);

fail:
	if (ret)
		kref_put(&mldev->kref, px4_mldev_release);
	return ret;
}

int px4_mldev_remove(struct px4_mldev *mldev, struct px4_device *px4)
{
	int i;
	unsigned int dev_id = px4->serial.dev_id - 1;
	unsigned int other_dev_id = (dev_id) ? 0 : 1;

	dev_dbg(px4->dev,
		"px4_mldev_remove: serial_number: %014llu, dev_id: %u\n",
		mldev->serial_number, dev_id + 1);

	if (dev_id > 1)
		return -EINVAL;

	mutex_lock(&mldev->lock);

	if (mldev->dev[dev_id] != px4) {
		mutex_unlock(&mldev->lock);
		return -EINVAL;
	}

	if (mldev->power_state[dev_id])
		mldev->backend_set_power(px4, false);

	mldev->dev[dev_id] = NULL;
	mldev->power_state[dev_id] = false;
	mldev->card_state[dev_id] = false;
	for (i = 0; i < 4; i++)
		mldev->chrdev_state[dev_id][i] = false;

	if (mldev->dev[other_dev_id] &&
	    !px4_mldev_has_power_user(mldev, other_dev_id) &&
	    mldev->power_state[other_dev_id]) {
		mldev->backend_set_power(mldev->dev[other_dev_id], false);
		mldev->power_state[other_dev_id] = false;
	}

	/*
	 * px4_mldev_release() destroys this mutex,
	 * so unlock before dropping the last reference
	 */
	mutex_unlock(&mldev->lock);
	kref_put(&mldev->kref, px4_mldev_release);
	return 0;
}

static bool px4_mldev_get_chrdev_status(struct px4_mldev *mldev,
				       unsigned int dev_id)
{
	bool *state = mldev->chrdev_state[dev_id];
	return (state[0] || state[1] || state[2] || state[3]);
}

static bool px4_mldev_has_power_user(struct px4_mldev *mldev,
				     unsigned int dev_id)
{
	return px4_mldev_get_chrdev_status(mldev, dev_id) ||
	       mldev->card_state[dev_id];
}

static bool px4_mldev_is_power_interlocking_required(struct px4_mldev *mldev,
						     unsigned int dev_id)
{
	bool ret = false;
	bool *state = mldev->chrdev_state[dev_id];

	switch (mldev->mode) {
	case PX4_MLDEV_S_ONLY_MODE:
		ret = state[0] || state[1];
		break;

	case PX4_MLDEV_S0_ONLY_MODE:
		ret = state[0];
		break;

	case PX4_MLDEV_S1_ONLY_MODE:
		ret = state[1];
		break;

	default:
		ret = state[0] || state[1] || state[2] || state[3];
		break;
	}

	return ret;
}

int px4_mldev_set_power(struct px4_mldev *mldev, struct px4_device *px4,
			unsigned int chrdev_id, bool state, bool *first)
{
	int ret = 0;
	unsigned int dev_id = px4->serial.dev_id - 1;
	unsigned int other_dev_id = (dev_id) ? 0 : 1;
	bool was_idle = false;
	bool self_powered_now = false;

	if (dev_id > 1 || chrdev_id > 3)
		return -EINVAL;

	dev_dbg(px4->dev,
		"px4_mldev_set_power: serial_number: %014llu, dev_id: %u, chrdev_id: %u state: %s\n",
		mldev->serial_number, dev_id, chrdev_id,
		(state) ? "true" : "false");
	dev_dbg(px4->dev,
		"px4_mldev_set_power: power_state: %s, %s\n",
		(mldev->power_state[0]) ? "true" : "false",
		(mldev->power_state[1]) ? "true" : "false");
	dev_dbg(px4->dev,
		"px4_mldev_set_power: chrdev_state[%u][%u]: %s\n",
		dev_id, chrdev_id, 
		(mldev->chrdev_state[dev_id][chrdev_id]) ? "true" : "false");

	mutex_lock(&mldev->lock);

	if (mldev->dev[dev_id] != px4) {
		ret = -EINVAL;
		goto exit;
	}

	if (mldev->chrdev_state[dev_id][chrdev_id] == state)
		goto exit;

	if (!state)
		mldev->chrdev_state[dev_id][chrdev_id] = false;

	if (!px4_mldev_get_chrdev_status(mldev, dev_id)) {
		was_idle = true;
		if (mldev->power_state[dev_id] != state &&
		    (state || (!mldev->card_state[dev_id] &&
			       !px4_mldev_is_power_interlocking_required(mldev, other_dev_id)))) {
			ret = mldev->backend_set_power(mldev->dev[dev_id],
						       state);
			if (ret && state)
				goto exit;

			mldev->power_state[dev_id] = state;
			if (state)
				self_powered_now = true;
		}
	}

	if (state)
		mldev->chrdev_state[dev_id][chrdev_id] = true;

	if (mldev->dev[other_dev_id]) {
		bool interlocking = px4_mldev_is_power_interlocking_required(mldev, dev_id);

		dev_dbg(px4->dev,
			"px4_mldev_set_power: interlocking: %s\n",
			(interlocking) ? "true" : "false");

		if (interlocking == state &&
		    mldev->power_state[other_dev_id] != interlocking &&
		    (state || !px4_mldev_has_power_user(mldev, other_dev_id))) {
			ret = mldev->backend_set_power(mldev->dev[other_dev_id],
						       state);
			if (ret && state) {
				/* 相方の電源投入に失敗した場合は今回の受信機要求を取り消し、今回新たに投入した自側電源だけ戻す */
				mldev->chrdev_state[dev_id][chrdev_id] = false;
				if (self_powered_now &&
				    !mldev->card_state[dev_id] &&
				    !px4_mldev_is_power_interlocking_required(mldev, other_dev_id)) {
					mldev->backend_set_power(mldev->dev[dev_id], false);
					mldev->power_state[dev_id] = false;
				}
				goto exit;
			}
			if (!ret || !state)
				mldev->power_state[other_dev_id] = state;
		}
	}

	if (state && first && was_idle)
		*first = true;

exit:
	mutex_unlock(&mldev->lock);
	return ret;
}

int px4_mldev_set_card_power(struct px4_mldev *mldev, struct px4_device *px4,
			     bool state)
{
	int ret = 0;
	unsigned int dev_id = px4->serial.dev_id - 1;
	unsigned int other_dev_id = (dev_id) ? 0 : 1;
	bool previous_state, should_power;

	if (dev_id > 1)
		return -EINVAL;

	mutex_lock(&mldev->lock);

	if (mldev->dev[dev_id] != px4) {
		ret = -EINVAL;
		goto exit;
	}

	if (mldev->card_state[dev_id] == state)
		goto exit;

	/* カードの要求を先に記録し、電源の投入に失敗したときだけ以前の状態へ戻す */
	previous_state = mldev->card_state[dev_id];
	mldev->card_state[dev_id] = state;

	/* 受信機が使用中なら、電源は受信機側の参照で入ったままになっている */
	if (px4_mldev_get_chrdev_status(mldev, dev_id))
		goto exit;

	/* カードを閉じても、相方の受信機が連動を必要としていれば電源を残す */
	should_power = state ||
		       px4_mldev_is_power_interlocking_required(mldev, other_dev_id);
	if (mldev->power_state[dev_id] == should_power)
		goto exit;

	ret = mldev->backend_set_power(px4, should_power);
	if (ret && should_power) {
		mldev->card_state[dev_id] = previous_state;
		goto exit;
	}

	mldev->power_state[dev_id] = should_power;

exit:
	mutex_unlock(&mldev->lock);
	return ret;
}
